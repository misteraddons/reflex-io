/*******************************************************************************
 * USB Host Input Library for Reflex Adapt
 * Implementation file
 *
 * Supports: PS3, PS4, PS5, Switch Pro, Xbox (via XInput), generic HID gamepads
 */

#include "../../../product_config.h"

#include "input_usb.h"
#include "input_usb_sony_touch.h"
#include "../../shared/input_button_bits.h"
#include <string.h>
#include <Arduino.h>
#include "../input_usb_host_service.h"

#ifdef ENABLE_INPUT_USB

#include <Adafruit_TinyUSB.h>
#include <tusb.h>
#include <class/hid/hid.h>
#include <class/hid/hid_host.h>
#include <host/usbh.h>
#include "../../../core/bluetooth_bond_storage.h"
#include "../../../core/controller_feedback_config.h"
#include "../../../core/hid_mapping_profiles.h"
#include "../../../core/usb_latency_trace.h"
#include "hid_descriptor_decoder.h"
#include "generic_hid_exact_maps.h"
#include "generic_hid_quirks.h"
#include "daptor_d9.h"
#include "gc_adapter_input_decoder.h"
#include "mini_console_input_decoder.h"
#include "sonik_dinput_decoder.h"
#include "steam_controller_input_decoder.h"
#include "usb_wheel_devices.h"
#include "sdl_gamecontrollerdb.h"
#include "../../../core/mapping_export_store.h"
#include "switch_nso_input_decoder.h"
#include "switch_pro_stick_calib.h"
#include "switch2_input_decoder.h"
#include "xgip_input_decoder.h"
#include "xid_input_decoder.h"
#include "xusb_wireless_report.h"
#ifdef ENABLE_XUSB_RECEIVER_COMPARE
#include "xusb_receiver_compare.h"
#endif
#ifdef ENABLE_XUSB_DISCONNECT_TRACE
#include "xusb_disconnect_trace.h"
#endif
#include "usb_host_input_retry.h"
#include "usb_report_snapshot.h"
#include "../../usb_bt_composite/usb_bt_identity.h"
#include "../../../platform/usb_host_bridge.h"
#include "../../usb_bt/usb_bt_hci_host.h"
#ifdef ENABLE_USB_AUTH_SIDECAR
#include "../../../output/auth/ps_auth_dongle_runtime.h"
#endif
#if defined(ENABLE_USB_XINPUT_HOST) || defined(ENABLE_USB_XINPUT_AUTH_HOST)
#include "../usb_xinput_host.h"
#include "../usb_xbox_wireless_adapter.h"
#endif

static bool receiverLoaderOwnsUsbBus() {
#ifdef ENABLE_XBOX_WIRELESS_ADAPTER_FIRMWARE_LAB
  return usb_xbox_wireless_adapter_bus_exclusive();
#else
  return false;
#endif
}

// PIO-USB timing should stay on CPU clocks that are multiples of 12MHz.
// Check at compile time if possible
#if defined(F_CPU) && (F_CPU != 120000000UL) && (F_CPU != 240000000UL)
  #warning "PIO-USB host should use a CPU frequency that is a 12MHz multiple; current test targets use 120MHz or 240MHz."
#endif

#ifndef MAX_USB_DEVICES
#define MAX_USB_DEVICES 4
#endif

#ifndef PIN_USB_HOST_DP
  #ifdef PIN_USB_HOST_DP_DEFAULT
    #define PIN_USB_HOST_DP PIN_USB_HOST_DP_DEFAULT
  #else
    #define PIN_USB_HOST_DP 6
  #endif
#endif

// Known controller VIDs
#define VID_SONY        0x054C
#define VID_NINTENDO    0x057E
#define VID_MICROSOFT   0x045E
#define VID_HORI        0x0F0D
#define VID_8BITDO      0x2DC8
#define VID_RAZER       0x1532
#define VID_PDP         0x0E6F
#define VID_POWERA      0x20D6
#define VID_SEGA        0x0CA3

// Sony PIDs
#define PID_PS3_CONTROLLER      0x0268
#define PID_PS4_CONTROLLER      0x05C4  // DS4 v1
#define PID_PS4_CONTROLLER_V2   0x09CC  // DS4 v2
#define PID_PS4_CONTROLLER_USB  0x0BA0  // DS4 USB adapter
#define PID_PS5_CONTROLLER      0x0CE6  // DualSense
#define PID_PS5_CONTROLLER_EDGE 0x0DF2  // DualSense Edge
#define PID_PS_CLASSIC           0x0CDA

// HORI Wireless Fighting Commander OCTA Pro personalities.
#define PID_HORI_OCTA_PRO_PS5    0x01C8
#define PID_HORI_OCTA_PRO_PS4    0x01CA

// Sega PIDs
#define PID_GENESIS_MINI         0x0024

// Nintendo PIDs
#define PID_SWITCH_PRO          0x2009
#define PID_SWITCH2_PRO         0x2069
#define PID_SWITCH_JOYCON_L     0x2006
#define PID_SWITCH_JOYCON_R     0x2007
#define PID_SWITCH_JOYCON_GRIP  0x200E
#define PID_SNES_CONTROLLER     0x2017
#define PID_N64_CONTROLLER      0x2019
#define PID_GENESIS_CONTROLLER  0x201E

// Controller type enum for internal use
typedef enum {
  CTRL_TYPE_UNKNOWN = 0,
  CTRL_TYPE_PS3,
  CTRL_TYPE_PS4,
  CTRL_TYPE_PS5,
  CTRL_TYPE_SWITCH_PRO,
  CTRL_TYPE_SWITCH2_PRO,
  CTRL_TYPE_SWITCH_JOYCON,
  CTRL_TYPE_SWITCH_NSO,  // NSO controllers (SNES, N64, Genesis)
  CTRL_TYPE_PS_CLASSIC,
  CTRL_TYPE_GENESIS_MINI,
  CTRL_TYPE_SONIK_DINPUT,
  CTRL_TYPE_STEAM_CONTROLLER,
  CTRL_TYPE_XINPUT,
  CTRL_TYPE_8BITDO,
  CTRL_TYPE_GENERIC_HID,
} controller_type_t;

// Device storage
enum : uint8_t {
  USB_DISPLAY_IDENTITY_DEFAULT = 0,
  USB_DISPLAY_IDENTITY_KK2P_ANDROID,
  USB_DISPLAY_IDENTITY_KK2P_DINPUT,
  USB_DISPLAY_IDENTITY_KK2P_XINPUT,
  USB_DISPLAY_IDENTITY_KK2P_SWITCH,
  USB_DISPLAY_IDENTITY_GC_WIRED,
  USB_DISPLAY_IDENTITY_GC_WAVEBIRD,
  USB_DISPLAY_IDENTITY_XINPUT_WHEEL,
};
constexpr uint8_t kXusbSubtypeWheel = 0x02;
constexpr uint32_t kKk2ModeTransitionWindowMs = 15000;
static uint32_t kk2_mode_transition_until_ms[5] = {};
static usb_input_device_t usb_devices[MAX_USB_DEVICES];
// Core1 writes usb_devices[slot].report (and mapping_revision) in place;
// core0's input poll copies them with inputusb_copy_device_report(). Every
// core1 write runs inside a UsbDeviceReportWrite so the copy is never half
// old and half new (usb_report_snapshot.h). Core0 never writes the report.
static uint32_t usb_report_sequence[MAX_USB_DEVICES] = {};

namespace {
class UsbDeviceReportWrite {
 public:
  explicit UsbDeviceReportWrite(uint8_t slot)
      : scope_(slot < MAX_USB_DEVICES ? &usb_report_sequence[slot]
                                      : nullptr) {}

 private:
  usb_report_snapshot::WriteScope scope_;
};
}  // namespace

static void publish_device_report(uint8_t slot,
                                  const usb_input_report_t& report) {
  if (slot >= MAX_USB_DEVICES) return;
  UsbDeviceReportWrite write(slot);
  usb_devices[slot].report = report;
}

static uint16_t inputusb_device_bcd(uint8_t dev_addr) {
  tusb_desc_device_t descriptor = {};
  return tuh_descriptor_get_device_local(dev_addr, &descriptor)
      ? descriptor.bcdDevice
      : 0;
}

typedef struct {
  volatile uint32_t sequence;
  uint32_t reset_generation;
  uint32_t report_count;
  uint32_t last_report_us;
  uint32_t last_gap_us;
  uint32_t min_gap_us;
  uint32_t max_gap_us;
} usb_input_report_rate_state_t;

static usb_input_report_rate_state_t
    usb_input_report_rate_states[MAX_USB_DEVICES];
static volatile uint32_t usb_input_report_rate_generation = 1;
static volatile uint32_t usb_input_report_rate_started_us = 0;
static volatile bool usb_input_report_rate_active = false;

static void record_input_report_timing(uint8_t slot) {
  if (slot >= MAX_USB_DEVICES) return;
  usb_devices[slot].input_report_count++;
  if (!__atomic_load_n(&usb_input_report_rate_active, __ATOMIC_RELAXED)) {
    return;
  }

  const uint32_t now = micros();
  const uint32_t generation = __atomic_load_n(
      &usb_input_report_rate_generation, __ATOMIC_ACQUIRE);
  usb_input_report_rate_state_t& state =
      usb_input_report_rate_states[slot];

  // USB callbacks have one writer (the USB-host core). The sequence counter
  // lets the management core take a bounded, lock-free snapshot.
  const uint32_t sequence =
      __atomic_load_n(&state.sequence, __ATOMIC_RELAXED);
  __atomic_store_n(&state.sequence, sequence + 1u, __ATOMIC_SEQ_CST);
  if (state.reset_generation != generation) {
    state.reset_generation = generation;
    state.report_count = 0;
    state.last_report_us = 0;
    state.last_gap_us = 0;
    state.min_gap_us = 0;
    state.max_gap_us = 0;
  }
  if (state.last_report_us != 0) {
    const uint32_t gap = now - state.last_report_us;
    state.last_gap_us = gap;
    if (state.min_gap_us == 0 || gap < state.min_gap_us) {
      state.min_gap_us = gap;
    }
    if (gap > state.max_gap_us) state.max_gap_us = gap;
  }
  state.last_report_us = now;
  state.report_count++;
  __atomic_store_n(&state.sequence, sequence + 2u, __ATOMIC_RELEASE);
}

// HID report parser state per device
typedef struct {
  uint8_t dev_addr;
  uint8_t instance;
  bool mounted;
  uint16_t vid;
  uint16_t pid;
  controller_type_t ctrl_type;

  // HID report descriptor info
  uint8_t report_id;
  bool has_report_id;
  bool switch_usb_init_needed;
  bool switch_usb_init_finished;
  uint8_t switch_usb_init_state;
  uint8_t switch_usb_pending_command;
  uint8_t switch_usb_sequence_step;
  uint8_t switch_usb_packet_number;
  uint8_t switch_usb_inflight_command;
  uint8_t switch_usb_expected_ack_report;
  uint8_t switch_usb_expected_ack_value;
  uint8_t switch_usb_retry_count;
  uint8_t switch_usb_restart_count;
  bool switch_usb_waiting_ack;
  bool switch_usb_waiting_input;
  uint32_t switch_usb_retry_at_ms;
  uint32_t switch_usb_ack_deadline_ms;
  bool switch_usb_rumble_enabled;
  bool switch_usb_rumble_enable_pending;
  uint32_t switch_usb_rumble_enable_sent_ms;
  uint32_t switch_usb_rumble_retry_at_ms;
  SwitchProStickCalibration switch_stick_calib;
  HidDescriptorLayout descriptor_layout;
  HidDecodedState decoded_state;
  GenericHidQuirkContext quirk_context;
  HidMappingProfileKey mapping_key;
  HidMappingProfile mapping_profile;
  bool has_mapping_profile;
  bool needs_mapping;
  bool database_mapping_candidate;
  uint8_t signature_family;  // HidSignatureFamily of the mounted descriptor
#if defined(ADAPT_FEATURE_DAPTOR_D9)
  bool daptor_d9;  // Reports name the attached controller (daptor_d9.h)
#endif
#ifdef ENABLE_HID_COMPAT_CAPTURE
  uint16_t capture_descriptor_length;
  bool capture_descriptor_truncated;
  uint32_t capture_report_sequence;
  uint8_t capture_descriptor[GENERIC_HID_QUIRK_DESCRIPTOR_CAPACITY];
#endif
} hid_device_info_t;

static hid_device_info_t hid_devices[MAX_USB_DEVICES];
static GcAdapterHostState gc_adapter;
static bool gc_adapter_report_rearm_pending = false;
// A mapping-profile flash write can interrupt an in-flight PIO-USB HID IN
// transfer. Core0 sets this request after changing a live map; core1 retries
// the receive queue until TinyUSB accepts it, avoiding a controller reboot.
static volatile bool generic_hid_report_rearm_pending[MAX_USB_DEVICES] = {};
// RetroZord also periodically re-arms mounted HID interfaces when a callback
// never arrives after TinyUSB accepted the previous request. Keep the same
// 64 ms failsafe without replacing the immediate rejected-request retry path.
static uint32_t hid_report_last_polled_at_ms[MAX_USB_DEVICES] = {};
#if defined(ADAPT_HAS_ONBOARD_USB_HUB)
// A mapping-profile flash write can also leave a downstream HID endpoint
// silent. Keep the physical-port recovery request pending until the hub
// service accepts it instead of losing a one-shot request while another
// recovery is active.
static volatile bool generic_hid_port_recovery_pending[MAX_USB_DEVICES] = {};
#endif

static uint8_t latency_input_class_for_hid(const hid_device_info_t& hid) {
  if (hid.ctrl_type != CTRL_TYPE_GENERIC_HID) {
    return USB_LATENCY_INPUT_KNOWN_HID;
  }
  if (hid.has_mapping_profile &&
      (hid.mapping_profile.flags &
       HID_MAPPING_PROFILE_DATABASE_CONFIRMED) != 0) {
    return USB_LATENCY_INPUT_SDL_HID;
  }
  return USB_LATENCY_INPUT_GENERIC_HID;
}

// TinyUSB invokes HID mount callbacks serially on the host task. Keep one
// bounded scratch buffer for guarded descriptor repairs rather than adding a
// full descriptor copy to every player slot.
static uint8_t generic_hid_quirk_descriptor[
    GENERIC_HID_QUIRK_DESCRIPTOR_CAPACITY];

enum UsbHidDebugOutcome : uint8_t {
  USB_HID_DEBUG_NONE = 0,
  USB_HID_DEBUG_MOUNTED,
  USB_HID_DEBUG_GC_ADAPTER,
  USB_HID_DEBUG_REJECTED_KBD_MOUSE,
  USB_HID_DEBUG_REJECTED_VENDOR,
  USB_HID_DEBUG_REJECTED_AUTH,
  USB_HID_DEBUG_REJECTED_NO_SLOT,
};

struct UsbLastHidDebugEvent {
  bool valid;
  uint8_t outcome;
  uint8_t dev_addr;
  uint8_t interface_number;
  uint8_t interface_protocol;
  uint8_t ctrl_type;
  uint16_t vid;
  uint16_t pid;
  uint16_t bcd_device;
  uint16_t descriptor_len;
  uint16_t stored_len;
  bool truncated;
  uint32_t descriptor_crc32;
  uint8_t descriptor_bytes[512];
};

static UsbLastHidDebugEvent last_hid_debug_event = {};

static __attribute__((noinline)) void record_last_hid_debug_event(
    uint8_t outcome, uint8_t dev_addr, uint8_t idx, uint8_t protocol,
    uint16_t vid, uint16_t pid, uint8_t ctrl_type,
    const uint8_t* report_desc, uint16_t desc_len) {
  const bool hasDescriptor = (report_desc != nullptr && desc_len > 0);
  if (!hasDescriptor && last_hid_debug_event.valid &&
      last_hid_debug_event.dev_addr == dev_addr &&
      last_hid_debug_event.interface_number == idx &&
      last_hid_debug_event.stored_len > 0) {
    last_hid_debug_event.outcome = outcome;
    last_hid_debug_event.ctrl_type = ctrl_type;
    return;
  }
  last_hid_debug_event.valid = true;
  last_hid_debug_event.outcome = outcome;
  last_hid_debug_event.dev_addr = dev_addr;
  last_hid_debug_event.interface_number = idx;
  last_hid_debug_event.interface_protocol = protocol;
  last_hid_debug_event.ctrl_type = ctrl_type;
  last_hid_debug_event.vid = vid;
  last_hid_debug_event.pid = pid;
  last_hid_debug_event.bcd_device = inputusb_device_bcd(dev_addr);
  last_hid_debug_event.descriptor_len = desc_len;
  last_hid_debug_event.stored_len = hasDescriptor
      ? min(desc_len, static_cast<uint16_t>(
            sizeof(last_hid_debug_event.descriptor_bytes)))
      : 0;
  last_hid_debug_event.truncated =
      hasDescriptor && desc_len > sizeof(last_hid_debug_event.descriptor_bytes);
  last_hid_debug_event.descriptor_crc32 =
      hasDescriptor ? hidDescriptorCrc32(report_desc, desc_len) : 0;
  if (last_hid_debug_event.stored_len > 0) {
    memcpy(last_hid_debug_event.descriptor_bytes, report_desc,
           last_hid_debug_event.stored_len);
  }
}

static const char* usb_hid_debug_outcome_name(uint8_t outcome) {
  static const char* const kNames[] = {
      "NONE", "OK", "GC", "KBD_MOUSE", "VENDOR", "AUTH", "NO_SLOT"};
  return outcome < (sizeof(kNames) / sizeof(kNames[0])) ? kNames[outcome] : "?";
}

static void print_hex_bytes(Print& out, const uint8_t* data, size_t len) {
  static const char kHex[] = "0123456789ABCDEF";
  char buf[65];
  size_t pos = 0;
  for (size_t i = 0; i < len; ++i) {
    buf[pos++] = kHex[(data[i] >> 4) & 0x0F];
    buf[pos++] = kHex[data[i] & 0x0F];
    if (pos == 64) {
      buf[pos] = '\0';
      out.print(buf);
      pos = 0;
    }
  }
  if (pos > 0) {
    buf[pos] = '\0';
    out.print(buf);
  }
}
static int bluetooth_hid_slot = -1;
static uint8_t bluetooth_controller_type_hint = BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
static uint8_t bluetooth_hid_last_controller_type = BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
static uint32_t bluetooth_hid_last_report_ms = 0;
static constexpr uint32_t kBluetoothHidStaleDisconnectMs = 2500;
static uint8_t xusb_last_rumble_left[MAX_USB_DEVICES] = {};
static uint8_t xusb_last_rumble_right[MAX_USB_DEVICES] = {};
static uint8_t xusb_pending_rumble_left[MAX_USB_DEVICES] = {};
static uint8_t xusb_pending_rumble_right[MAX_USB_DEVICES] = {};
static bool xusb_rumble_initialized[MAX_USB_DEVICES] = {};
static bool xusb_rumble_dirty[MAX_USB_DEVICES] = {};
static uint8_t xusb_init_phase[MAX_USB_DEVICES] = {};
static uint8_t ps4_pending_rumble_left[MAX_USB_DEVICES] = {};
static uint8_t ps4_pending_rumble_right[MAX_USB_DEVICES] = {};
static uint8_t ps4_last_rumble_left[MAX_USB_DEVICES] = {};
static uint8_t ps4_last_rumble_right[MAX_USB_DEVICES] = {};
static bool ps4_rumble_initialized[MAX_USB_DEVICES] = {};
static bool ps4_rumble_dirty[MAX_USB_DEVICES] = {};
static bool dualsense_led_ownership_initialized[MAX_USB_DEVICES] = {};
static uint8_t ps4_pending_led_r[MAX_USB_DEVICES] = {};
static uint8_t ps4_pending_led_g[MAX_USB_DEVICES] = {};
static uint8_t ps4_pending_led_b[MAX_USB_DEVICES] = {};
static uint8_t ps4_pending_player_leds[MAX_USB_DEVICES] = {};
static uint8_t ps4_last_led_r[MAX_USB_DEVICES] = {};
static uint8_t ps4_last_led_g[MAX_USB_DEVICES] = {};
static uint8_t ps4_last_led_b[MAX_USB_DEVICES] = {};
static uint8_t ps4_last_player_leds[MAX_USB_DEVICES] = {};
static bool ps3_control_transfer_pending[MAX_USB_DEVICES] = {};
static uint8_t ps3_control_payload[MAX_USB_DEVICES][48] = {};
static bool ps3_pair_transfer_pending[MAX_USB_DEVICES] = {};
static bool ps3_pair_verify_transfer_pending[MAX_USB_DEVICES] = {};
static uint8_t ps3_pair_payload[MAX_USB_DEVICES][8] = {};
static uint8_t ps3_pair_readback[MAX_USB_DEVICES][8] = {};
static volatile bool ps3_pair_request_pending[MAX_USB_DEVICES] = {};
static volatile bool ps3_pair_verify_request_pending[MAX_USB_DEVICES] = {};
static volatile bool ps3_pair_verified[MAX_USB_DEVICES] = {};
static uint32_t ps3_pair_retry_at_ms[MAX_USB_DEVICES] = {};
static uint8_t ps3_pair_host_address[6] = {};
static uint8_t switch_pending_rumble_left[MAX_USB_DEVICES] = {};
static uint8_t switch_pending_rumble_right[MAX_USB_DEVICES] = {};
static uint8_t switch_last_rumble_left[MAX_USB_DEVICES] = {};
static uint8_t switch_last_rumble_right[MAX_USB_DEVICES] = {};
static bool switch_rumble_initialized[MAX_USB_DEVICES] = {};
static bool switch_rumble_dirty[MAX_USB_DEVICES] = {};
static uint32_t switch_rumble_last_sent_ms[MAX_USB_DEVICES] = {};
static uint8_t usb_logical_player[MAX_USB_DEVICES] = {};
// Player quadrant last sent to an Xbox 360 wireless receiver slot.
static uint8_t xusb_led_sent_player[MAX_USB_DEVICES] = {};
// Core0 saved or reset a generic-HID map; core1 re-applies it to the report.
static volatile bool generic_hid_reapply_pending[MAX_USB_DEVICES] = {};
static usb_host_input_retry::PacedRetry sony_identity_retry[MAX_USB_DEVICES] = {};
static usb_host_input_retry::PacedRetry ds3_enable_retry[MAX_USB_DEVICES] = {};
static SteamControllerDecoderState steam_controller_state[MAX_USB_DEVICES] = {};
static uint8_t steam_feature_payload[kSteamControllerFeatureReportLength] = {};
static uint8_t steam_feature_inflight_dev_addr = 0;
static uint32_t steam_feature_inflight_since_ms = 0;
static usb_host_input_retry::RejectedHidInterfaces<CFG_TUH_DEVICE_MAX>
    rejected_hid_interfaces;

static void clear_xusb_slot_runtime(uint8_t slot) {
  if (slot >= MAX_USB_DEVICES) {
    return;
  }
  xusb_last_rumble_left[slot] = 0;
  xusb_last_rumble_right[slot] = 0;
  xusb_pending_rumble_left[slot] = 0;
  xusb_pending_rumble_right[slot] = 0;
  xusb_rumble_initialized[slot] = false;
  xusb_rumble_dirty[slot] = false;
  xusb_init_phase[slot] = 0;
  xusb_led_sent_player[slot] = usb_host_input_retry::kXusbLedNotSent;
}

static void clear_ps4_slot_runtime(uint8_t slot) {
  if (slot >= MAX_USB_DEVICES) {
    return;
  }
  ps4_pending_rumble_left[slot] = 0;
  ps4_pending_rumble_right[slot] = 0;
  ps4_last_rumble_left[slot] = 0;
  ps4_last_rumble_right[slot] = 0;
  ps4_rumble_initialized[slot] = false;
  ps4_rumble_dirty[slot] = false;
  dualsense_led_ownership_initialized[slot] = false;
  ps4_pending_led_r[slot] = 0;
  ps4_pending_led_g[slot] = 0;
  ps4_pending_led_b[slot] = 0;
  ps4_pending_player_leds[slot] = 0;
  ps4_last_led_r[slot] = 0;
  ps4_last_led_g[slot] = 0;
  ps4_last_led_b[slot] = 0;
  ps4_last_player_leds[slot] = 0;
  ps3_control_transfer_pending[slot] = false;
  memset(ps3_control_payload[slot], 0, sizeof(ps3_control_payload[slot]));
  ps3_pair_transfer_pending[slot] = false;
  ps3_pair_verify_transfer_pending[slot] = false;
  ps3_pair_request_pending[slot] = false;
  ps3_pair_verify_request_pending[slot] = false;
  ps3_pair_verified[slot] = false;
  ps3_pair_retry_at_ms[slot] = 0;
  memset(ps3_pair_payload[slot], 0, sizeof(ps3_pair_payload[slot]));
  memset(ps3_pair_readback[slot], 0, sizeof(ps3_pair_readback[slot]));
}

static void clear_switch_slot_runtime(uint8_t slot) {
  if (slot >= MAX_USB_DEVICES) {
    return;
  }
  switch_pending_rumble_left[slot] = 0;
  switch_pending_rumble_right[slot] = 0;
  switch_last_rumble_left[slot] = 0;
  switch_last_rumble_right[slot] = 0;
  switch_rumble_initialized[slot] = false;
  switch_rumble_dirty[slot] = false;
  switch_rumble_last_sent_ms[slot] = 0;
}

static void complete_switch_rumble_transfer(uint8_t slot, uint8_t left,
                                            uint8_t right, bool success) {
  if (slot >= MAX_USB_DEVICES) {
    return;
  }
  if (!success) {
    switch_rumble_dirty[slot] = true;
    return;
  }

  switch_last_rumble_left[slot] = left;
  switch_last_rumble_right[slot] = right;
  switch_rumble_initialized[slot] = true;
  switch_rumble_last_sent_ms[slot] = millis();
  switch_rumble_dirty[slot] =
      switch_pending_rumble_left[slot] != left ||
      switch_pending_rumble_right[slot] != right;
}

// Track number of connected devices for debug display. Keep this address-based
// so a recovery-mounted HID interface does not double count a device whose
// generic mount callback already fired.
static uint8_t usb_device_count = 0;
static usb_input_debug_status_t usb_input_debug = {};
static bool usb_device_addr_counted[CFG_TUH_DEVICE_MAX + 1] = {};
static uint32_t next_connection_order = 1;

static void clear_usb_device_slot(uint8_t slot) {
  if (slot >= MAX_USB_DEVICES) {
    return;
  }
  {
    UsbDeviceReportWrite write(slot);
    memset(&usb_devices[slot], 0, sizeof(usb_devices[slot]));
  }
  memset(&hid_devices[slot], 0, sizeof(hid_devices[slot]));
  hid_report_last_polled_at_ms[slot] = 0;
  __atomic_store_n(&generic_hid_report_rearm_pending[slot], false,
                   __ATOMIC_RELEASE);
  __atomic_store_n(&generic_hid_reapply_pending[slot], false,
                   __ATOMIC_RELEASE);
  usb_host_input_retry::pacedRetryReset(sony_identity_retry[slot]);
  usb_host_input_retry::pacedRetryReset(ds3_enable_retry[slot]);
  steam_controller_state[slot].reset();
#if defined(ADAPT_HAS_ONBOARD_USB_HUB)
  __atomic_store_n(&generic_hid_port_recovery_pending[slot], false,
                   __ATOMIC_RELEASE);
#endif
  clear_xusb_slot_runtime(slot);
  clear_ps4_slot_runtime(slot);
  clear_switch_slot_runtime(slot);
  const int8_t gcPort = gc_adapter.portForSlot(slot);
  if (gcPort >= 0) {
    gc_adapter.clearPort(static_cast<uint8_t>(gcPort));
  }
  usb_logical_player[slot] = slot;
  if (bluetooth_hid_slot == slot) {
    bluetooth_hid_slot = -1;
    bluetooth_controller_type_hint = BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
    bluetooth_hid_last_controller_type = BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
    bluetooth_hid_last_report_ms = 0;
  }
}

static void mark_device_connected(uint8_t slot) {
  if (slot >= MAX_USB_DEVICES) {
    return;
  }
  if (!usb_devices[slot].connected) {
    usb_devices[slot].connection_order = next_connection_order++;
    if (next_connection_order == 0) {
      next_connection_order = 1;
    }
  }
  usb_devices[slot].connected = true;
}

// Core0 changed this slot's live map. Core1 applies it to the report and
// bumps mapping_revision in one write (service_generic_hid_reapply()), so
// the poll never pairs the new revision with a report mapped the old way.
static void publish_mapping_revision(uint8_t slot) {
  if (slot >= MAX_USB_DEVICES) return;
  __atomic_store_n(&generic_hid_reapply_pending[slot], true,
                   __ATOMIC_RELEASE);
}

static void service_generic_hid_reapply(void) {
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    if (!__atomic_exchange_n(&generic_hid_reapply_pending[slot], false,
                             __ATOMIC_ACQ_REL)) {
      continue;
    }
    hid_device_info_t& hid = hid_devices[slot];
    UsbDeviceReportWrite write(slot);
    if (hid.mounted && hid.descriptor_layout.valid) {
      hidApplyMappingProfile(hid.descriptor_layout, hid.decoded_state,
                             hid.mapping_profile, usb_devices[slot].report);
    }
    if (++usb_devices[slot].mapping_revision == 0) {
      usb_devices[slot].mapping_revision = 1;
    }
  }
}

static void recover_generic_hid_after_mapping_change(uint8_t slot) {
  if (slot >= MAX_USB_DEVICES) return;
  __atomic_store_n(&generic_hid_report_rearm_pending[slot], true,
                   __ATOMIC_RELEASE);
#if defined(ADAPT_HAS_ONBOARD_USB_HUB)
  // Erasing the internal profile sector pauses RP2040 USB-host servicing long
  // enough for some generic HID pads (Amazon Luna included) to stop their IN
  // stream. Re-enumerate only that physical receptacle; the upstream USB
  // personality and every other controller/player remain undisturbed.
  const uint8_t port = usb_devices[slot].topology_root_port;
  if (port >= 1 && port <= 4) {
    __atomic_store_n(&generic_hid_port_recovery_pending[slot], true,
                     __ATOMIC_RELEASE);
  }
#endif
}

static void count_mounted_device_addr(uint8_t daddr) {
  if (daddr == 0 || daddr > CFG_TUH_DEVICE_MAX || usb_device_addr_counted[daddr]) {
    return;
  }
  usb_device_addr_counted[daddr] = true;
  usb_device_count++;
}

static void uncount_mounted_device_addr(uint8_t daddr) {
  if (daddr == 0 || daddr > CFG_TUH_DEVICE_MAX || !usb_device_addr_counted[daddr]) {
    return;
  }
  usb_device_addr_counted[daddr] = false;
  if (usb_device_count > 0) usb_device_count--;
}

static bool request_hid_report(uint8_t dev_addr, uint8_t idx) {
  usb_input_debug.report_request_count++;
  usb_input_debug.last_dev_addr = dev_addr;
  usb_input_debug.last_instance = idx;
  const bool ok = tuh_hid_receive_report(dev_addr, idx);
  usb_input_debug.last_report_request_ok = ok ? 1 : 0;
  if (ok) {
    usb_input_debug.report_request_success_count++;
  } else {
    usb_input_debug.report_request_fail_count++;
  }
  return ok;
}

// The onboard hub port a device is plugged into, itself or through a hub of its
// own. 0 when that can't be read.
static uint8_t onboard_hub_port(uint8_t dev_addr) {
  uint8_t port = 0;
  tuh_bus_info_t busInfo = {};
  for (uint8_t depth = 0; depth < 4 && dev_addr != 0 &&
       tuh_bus_info_get(dev_addr, &busInfo) && busInfo.hub_addr != 0; ++depth) {
    port = busInfo.hub_port;
    dev_addr = busInfo.hub_addr;
  }
  return port;
}

// A port recovery resets one port and may take 12 s over a pad that never
// starts. Only that port's reports wait for it: the other pads keep reporting,
// as they do while a newly plugged pad enumerates.
static bool hub_recovery_holds(uint8_t dev_addr) {
  if (!usb_host_service_hub_recovery_active()) return false;
  const uint8_t port = onboard_hub_port(dev_addr);
  return port == 0 || port == usb_host_service_hub_recovery_port();
}

static uint8_t connected_input_device_count(void) {
  uint8_t count = 0;
  for (uint8_t i = 0; i < MAX_USB_DEVICES; ++i) {
    if (usb_devices[i].connected) {
      count++;
    }
  }
  return count;
}

static bool send_hid_report(uint8_t dev_addr, uint8_t idx, uint8_t report_id, const void* report, uint16_t len) {
  usb_input_debug.report_send_count++;
  usb_input_debug.last_dev_addr = dev_addr;
  usb_input_debug.last_instance = idx;
  const bool ok = tuh_hid_send_report(dev_addr, idx, report_id, report, len);
  usb_input_debug.last_report_send_ok = ok ? 1 : 0;
  if (ok) {
    usb_input_debug.report_send_success_count++;
  } else {
    usb_input_debug.report_send_fail_count++;
  }
  return ok;
}

static bool is_switch_usb_init_controller(controller_type_t ctrl_type) {
  return ctrl_type == CTRL_TYPE_SWITCH_PRO ||
         ctrl_type == CTRL_TYPE_SWITCH_JOYCON ||
         ctrl_type == CTRL_TYPE_SWITCH_NSO;
}

static uint8_t switch_usb_init_slot(const hid_device_info_t* hid) {
  return hid != nullptr
      ? static_cast<uint8_t>(hid - hid_devices)
      : MAX_USB_DEVICES;
}

static void set_switch_neutral_rumble(const hid_device_info_t* hid,
                                      uint8_t out[4]) {
  // SDL uses the true zero-amplitude encoding for Nintendo's N64 PID because
  // the 8BitDo 64 controller can interpret the standard neutral value as a
  // brief rumble. Other Switch-family pads require the standard neutral.
  if (hid != nullptr && hid->vid == VID_NINTENDO &&
      hid->pid == PID_N64_CONTROLLER) {
    out[0] = 0x00;
    out[1] = 0x00;
    out[2] = 0x01;
    out[3] = 0x40;
  } else {
    out[0] = 0x00;
    out[1] = 0x01;
    out[2] = 0x40;
    out[3] = 0x40;
  }
}

static bool send_switch_usb_command(uint8_t dev_addr, uint8_t idx, uint8_t command) {
  // Match Linux hid-nintendo: USB initialization reports are exactly the
  // output report ID plus one command byte. Licensed/8BitDo controllers can
  // reject the old ten-byte packet even though official pads tolerate it.
  const uint8_t switch_command_report[2] = {0x80, command};
  return send_hid_report(
      dev_addr, idx, 0, switch_command_report, sizeof(switch_command_report));
}

constexpr uint8_t kSwitchUsbInitSequence[] = {
    0x02,  // Handshake.
    0x03,  // Enable 3 Mbit UART.
    0x02,  // Handshake again after the baud-rate change.
    0x04,  // Disable the USB inactivity timeout.
};
constexpr uint8_t kSwitchUsbSetFullReport = 0xA0;
constexpr uint8_t kSwitchUsbRequestInfo = 0xA1;
constexpr uint8_t kSwitchUsbReadFactoryCalib = 0xA2;
constexpr uint8_t kSwitchUsbCommandReply = 0x81;
constexpr uint8_t kSwitchUsbSubcommandReply = 0x21;
constexpr uint8_t kSwitchUsbMaxCommandRetries = 3;
constexpr uint8_t kSwitchUsbFastRestartLimit = 3;
constexpr uint32_t kSwitchUsbAckTimeoutMs = 1000;
constexpr uint32_t kSwitchUsbCalibAckTimeoutMs = 250;
constexpr uint32_t kSwitchUsbDeviceInfoAckTimeoutMs = 2000;
constexpr uint32_t kSwitchUsbFirstInputTimeoutMs = 1000;
constexpr uint32_t kSwitchUsbCommandGapMs = 8;
constexpr uint32_t kSwitchUsbSubcommandGapMs = 20;
constexpr uint32_t kSwitchUsbNoTimeoutSettleMs = 100;
constexpr uint32_t kSwitchUsbRetryDelayMs = 20;
constexpr uint32_t kSwitchUsbRestartDelayMs = 100;
constexpr uint32_t kSwitchUsbRecoveryCooldownMs = 1000;

static bool send_switch_usb_subcommand(
    hid_device_info_t* hid, uint8_t subcommand,
    const uint8_t* data, uint8_t dataLength) {
  if (hid == nullptr) return false;
  uint8_t payload[16] = {};
  payload[0] =
      static_cast<uint8_t>(hid->switch_usb_packet_number++ & 0x0F);
  set_switch_neutral_rumble(hid, payload + 1);
  memcpy(payload + 5, payload + 1, 4);
  payload[9] = subcommand;
  if (data != nullptr && dataLength > 0) {
    memcpy(payload + 10, data, min(dataLength, static_cast<uint8_t>(6)));
  }
  return send_hid_report(
      hid->dev_addr, hid->instance, 0x01, payload,
      static_cast<uint16_t>(10 + dataLength));
}

static bool send_switch_usb_set_full_report(
    hid_device_info_t* hid) {
  const uint8_t reportMode = 0x30;
  return send_switch_usb_subcommand(hid, 0x03, &reportMode, 1);
}

static bool send_switch_usb_request_info(
    hid_device_info_t* hid) {
  return send_switch_usb_subcommand(hid, 0x02, nullptr, 0);
}

static bool send_switch_usb_read_factory_calib(
    hid_device_info_t* hid) {
  const uint8_t spiReq[5] = {0x3Du, 0x60u, 0x00u, 0x00u, 18u};
  return send_switch_usb_subcommand(hid, 0x10, spiReq, sizeof(spiReq));
}

static uint8_t switch_rumble_amplitude_index(uint8_t amplitude) {
  return static_cast<uint8_t>(
      (static_cast<uint16_t>(amplitude) * 100u + 127u) / 255u);
}

static void encode_switch_rumble_motor(const hid_device_info_t* hid,
                                       uint8_t lowFrequencyAmplitude,
                                       uint8_t highFrequencyAmplitude,
                                       uint8_t out[4]) {
  if (lowFrequencyAmplitude == 0 && highFrequencyAmplitude == 0) {
    set_switch_neutral_rumble(hid, out);
    return;
  }

  constexpr uint16_t kHighFrequency = 0x0074;
  constexpr uint8_t kLowFrequency = 0x3D;
  const uint8_t highIndex =
      switch_rumble_amplitude_index(highFrequencyAmplitude);
  const uint8_t lowIndex =
      switch_rumble_amplitude_index(lowFrequencyAmplitude);
  const uint8_t highAmplitude = static_cast<uint8_t>(highIndex * 2u);
  const uint16_t lowAmplitude = static_cast<uint16_t>(
      0x40u + (lowIndex / 2u) + ((lowIndex & 1u) ? 0x8000u : 0u));

  out[0] = static_cast<uint8_t>(kHighFrequency);
  out[1] = static_cast<uint8_t>(
      highAmplitude | ((kHighFrequency >> 8) & 0x01u));
  out[2] = static_cast<uint8_t>(
      kLowFrequency | ((lowAmplitude >> 8) & 0x80u));
  out[3] = static_cast<uint8_t>(lowAmplitude);
}

static bool send_switch_usb_rumble(hid_device_info_t* hid,
                                   uint8_t lowFrequencyAmplitude,
                                   uint8_t highFrequencyAmplitude) {
  if (hid == nullptr || !hid->mounted) return false;
  if (!hid->switch_usb_rumble_enabled) {
    const uint32_t now = millis();
    const uint8_t slot = switch_usb_init_slot(hid);
    if (hid->switch_usb_rumble_enable_pending) {
      // A successful USB OUT transfer is not enough: the controller must
      // answer report 0x21 with an ACK for subcommand 0x48. Retry a missing
      // response at a bounded cadence instead of getting stuck forever.
      if (now - hid->switch_usb_rumble_enable_sent_ms < 100u) {
        return false;
      }
      hid->switch_usb_rumble_enable_pending = false;
      hid->switch_usb_rumble_retry_at_ms = now + 30u;
      if (slot < MAX_USB_DEVICES) {
        usb_devices[slot].switch_rumble_enable_pending = 0;
        usb_devices[slot].switch_rumble_enable_fail_count++;
      }
    }
    if (hid->switch_usb_rumble_retry_at_ms != 0 &&
        static_cast<uint32_t>(hid->switch_usb_rumble_retry_at_ms - now - 1u) < 30u) {
      return false;
    }
    const uint8_t enable = 1;
    if (send_switch_usb_subcommand(hid, 0x48, &enable, 1)) {
      hid->switch_usb_rumble_enable_pending = true;
      hid->switch_usb_rumble_enable_sent_ms = now;
      if (slot < MAX_USB_DEVICES) {
        usb_devices[slot].switch_rumble_enable_pending = 1;
        usb_devices[slot].switch_rumble_enable_attempt_count++;
      }
    } else {
      hid->switch_usb_rumble_retry_at_ms = now + 30u;
      if (slot < MAX_USB_DEVICES) {
        usb_devices[slot].switch_rumble_enable_fail_count++;
      }
    }
    return false;
  }

  // Some licensed Switch-compatible pads (including the GuliKit KK2 Pro)
  // permanently NAK standalone report 0x10 over USB. Report 0x01 carries the
  // same two rumble fields before its subcommand, and vibration-enable 0x48 is
  // already acknowledged by every Switch-family pad supported here. Refresh
  // that accepted packet with the current motor values instead of poisoning
  // the interrupt OUT endpoint with an unrecoverable 0x10 transfer.
  uint8_t payload[11] = {};
  payload[0] =
      static_cast<uint8_t>(hid->switch_usb_packet_number++ & 0x0Fu);
  encode_switch_rumble_motor(hid, lowFrequencyAmplitude,
                             highFrequencyAmplitude, payload + 1);
  memcpy(payload + 5, payload + 1, 4);
  payload[9] = 0x48;
  payload[10] = 1;
  return send_hid_report(hid->dev_addr, hid->instance, 0x01,
                         payload, sizeof(payload));
}

static void queue_switch_usb_command(hid_device_info_t* hid, uint8_t command) {
  if (hid == nullptr) return;
  hid->switch_usb_pending_command = command;
  hid->switch_usb_retry_at_ms = millis() + 1;
  const uint8_t slot = switch_usb_init_slot(hid);
  if (slot < MAX_USB_DEVICES) {
    usb_devices[slot].switch_init_pending = command;
  }
}

static void clear_switch_usb_wait(hid_device_info_t* hid) {
  if (hid == nullptr) return;
  hid->switch_usb_inflight_command = 0;
  hid->switch_usb_expected_ack_report = 0;
  hid->switch_usb_expected_ack_value = 0;
  hid->switch_usb_waiting_ack = false;
  hid->switch_usb_waiting_input = false;
  hid->switch_usb_ack_deadline_ms = 0;
}

static void restart_switch_usb_init(hid_device_info_t* hid) {
  if (hid == nullptr) return;
  clear_switch_usb_wait(hid);
  hid->switch_usb_pending_command = 0;
  hid->switch_usb_init_finished = false;
  hid->switch_usb_init_state = 0;
  hid->switch_usb_sequence_step = 0;
  hid->switch_usb_retry_count = 0;
  if (hid->switch_usb_restart_count != 0xFFu) {
    hid->switch_usb_restart_count++;
  }
  queue_switch_usb_command(hid, kSwitchUsbInitSequence[0]);
  hid->switch_usb_retry_at_ms = millis() +
      (hid->switch_usb_restart_count <= kSwitchUsbFastRestartLimit
           ? kSwitchUsbRestartDelayMs
           : kSwitchUsbRecoveryCooldownMs);
  const uint8_t slot = switch_usb_init_slot(hid);
  if (slot < MAX_USB_DEVICES) {
    usb_devices[slot].switch_init_state = 0;
  }
}

static void retry_or_restart_switch_usb_command(hid_device_info_t* hid,
                                                 uint8_t command) {
  if (hid == nullptr) return;
  const uint8_t slot = switch_usb_init_slot(hid);
  if (slot < MAX_USB_DEVICES) {
    usb_devices[slot].switch_init_fail_count++;
  }
  clear_switch_usb_wait(hid);
  hid->switch_usb_retry_count++;
  if (hid->switch_usb_retry_count < kSwitchUsbMaxCommandRetries) {
    queue_switch_usb_command(hid, command);
    hid->switch_usb_retry_at_ms = millis() + kSwitchUsbRetryDelayMs;
    return;
  }
  if (command == 0x03 &&
      hid->switch_usb_sequence_step < sizeof(kSwitchUsbInitSequence) &&
      kSwitchUsbInitSequence[hid->switch_usb_sequence_step] == 0x03) {
    // Linux hid-nintendo continues at the controller's default baud when the
    // optional 3 Mbit switch is rejected. After bounded attempts, advance to
    // the second handshake instead of restarting this failing command forever.
    hid->switch_usb_retry_count = 0;
    hid->switch_usb_sequence_step++;
    if (hid->switch_usb_sequence_step < sizeof(kSwitchUsbInitSequence)) {
      queue_switch_usb_command(
          hid, kSwitchUsbInitSequence[hid->switch_usb_sequence_step]);
      hid->switch_usb_retry_at_ms = millis() + kSwitchUsbCommandGapMs;
    }
    return;
  }
  restart_switch_usb_init(hid);
}

static void begin_switch_usb_ack_wait(hid_device_info_t* hid,
                                      uint8_t command,
                                      uint8_t reportId,
                                      uint8_t ackValue) {
  if (hid == nullptr) return;
  hid->switch_usb_inflight_command = command;
  hid->switch_usb_expected_ack_report = reportId;
  hid->switch_usb_expected_ack_value = ackValue;
  hid->switch_usb_waiting_ack = true;
  hid->switch_usb_waiting_input = false;
  const uint32_t timeoutMs = command == kSwitchUsbRequestInfo
      ? kSwitchUsbDeviceInfoAckTimeoutMs
      : (command == kSwitchUsbReadFactoryCalib
             ? kSwitchUsbCalibAckTimeoutMs
             : kSwitchUsbAckTimeoutMs);
  hid->switch_usb_ack_deadline_ms = millis() + timeoutMs;
}

static void finish_switch_usb_init(hid_device_info_t* hid) {
  if (hid == nullptr) return;
  clear_switch_usb_wait(hid);
  hid->switch_usb_pending_command = 0;
  hid->switch_usb_sequence_step = sizeof(kSwitchUsbInitSequence);
  hid->switch_usb_retry_count = 0;
  hid->switch_usb_restart_count = 0;
  hid->switch_usb_init_state = 0x30;
  hid->switch_usb_init_finished = true;
  const uint8_t slot = switch_usb_init_slot(hid);
  if (slot < MAX_USB_DEVICES) {
    usb_devices[slot].switch_init_pending = 0;
    usb_devices[slot].switch_init_state = 0x30;
  }
}

static void service_switch_usb_command(hid_device_info_t* hid) {
  if (hid == nullptr || !hid->mounted) return;

  const uint32_t now = millis();
  if (hid->switch_usb_waiting_ack &&
      static_cast<int32_t>(now - hid->switch_usb_ack_deadline_ms) >= 0) {
    const uint8_t command = hid->switch_usb_inflight_command;
    if (command == kSwitchUsbReadFactoryCalib) {
      // Optional calibration read: keep nominal Switch Pro range and continue.
      clear_switch_usb_wait(hid);
      hid->switch_usb_retry_count = 0;
      queue_switch_usb_command(hid, kSwitchUsbSetFullReport);
      hid->switch_usb_retry_at_ms = now + kSwitchUsbSubcommandGapMs;
      return;
    }
    retry_or_restart_switch_usb_command(hid, command);
    return;
  }
  if (hid->switch_usb_waiting_input &&
      static_cast<int32_t>(now - hid->switch_usb_ack_deadline_ms) >= 0) {
    const uint8_t slot = switch_usb_init_slot(hid);
    if (slot < MAX_USB_DEVICES) {
      usb_devices[slot].switch_init_fail_count++;
    }
    restart_switch_usb_init(hid);
    return;
  }
  if (hid->switch_usb_waiting_ack || hid->switch_usb_waiting_input ||
      hid->switch_usb_pending_command == 0 ||
      static_cast<int32_t>(now - hid->switch_usb_retry_at_ms) < 0) {
    return;
  }

  const uint8_t command = hid->switch_usb_pending_command;
  const uint8_t slot = switch_usb_init_slot(hid);
  if (slot < MAX_USB_DEVICES) {
    usb_devices[slot].switch_init_attempt_count++;
  }
  bool sent = false;
  if (command == kSwitchUsbSetFullReport) {
    sent = send_switch_usb_set_full_report(hid);
  } else if (command == kSwitchUsbRequestInfo) {
    sent = send_switch_usb_request_info(hid);
  } else if (command == kSwitchUsbReadFactoryCalib) {
    sent = send_switch_usb_read_factory_calib(hid);
  } else {
    sent = send_switch_usb_command(
        hid->dev_addr, hid->instance, command);
  }
  if (!sent) {
    if (command == kSwitchUsbReadFactoryCalib) {
      hid->switch_usb_pending_command = 0;
      queue_switch_usb_command(hid, kSwitchUsbSetFullReport);
      hid->switch_usb_retry_at_ms = now + kSwitchUsbSubcommandGapMs;
      return;
    }
    retry_or_restart_switch_usb_command(hid, command);
    return;
  }

  hid->switch_usb_pending_command = 0;
  hid->switch_usb_init_state = command;
  if (slot < MAX_USB_DEVICES) {
    usb_devices[slot].switch_init_pending = 0;
    usb_devices[slot].switch_init_state =
        command == kSwitchUsbSetFullReport ? 0x30 :
        (command == kSwitchUsbRequestInfo || command == kSwitchUsbReadFactoryCalib)
            ? 0x21 : command;
  }

  if (command == kSwitchUsbRequestInfo) {
    begin_switch_usb_ack_wait(
        hid, command, kSwitchUsbSubcommandReply, 0x02);
  } else if (command == kSwitchUsbReadFactoryCalib) {
    begin_switch_usb_ack_wait(
        hid, command, kSwitchUsbSubcommandReply, 0x10);
  } else if (command == kSwitchUsbSetFullReport) {
    begin_switch_usb_ack_wait(
        hid, command, kSwitchUsbSubcommandReply, 0x03);
  } else if (command == 0x04) {
    // Linux hid-nintendo deliberately does not wait for an 0x81/0x04 reply.
    // Give the controller its required settle interval, then start the
    // acknowledgement-driven subcommand phase.
    if (hid->switch_usb_sequence_step < sizeof(kSwitchUsbInitSequence)) {
      hid->switch_usb_sequence_step++;
    }
    hid->switch_usb_retry_count = 0;
    queue_switch_usb_command(hid, kSwitchUsbRequestInfo);
    hid->switch_usb_retry_at_ms = now + kSwitchUsbNoTimeoutSettleMs;
  } else {
    begin_switch_usb_ack_wait(
        hid, command, kSwitchUsbCommandReply, command);
  }
}

static bool process_switch_usb_init_report(
    hid_device_info_t* hid, const uint8_t* report, uint16_t len) {
  if (hid == nullptr || !hid->switch_usb_init_needed ||
      report == nullptr || len == 0) {
    return false;
  }

  // USB command replies are protocol-only. Advance 02 -> 03 -> 02 only when
  // the controller acknowledges the exact command in flight. Report 04 is
  // the one Linux-compatible exception and is advanced on submission.
  if (report[0] == kSwitchUsbCommandReply) {
    if (!hid->switch_usb_init_finished && len >= 2 &&
        hid->switch_usb_waiting_ack &&
        hid->switch_usb_expected_ack_report == kSwitchUsbCommandReply &&
        report[1] == hid->switch_usb_expected_ack_value) {
      const uint8_t command = hid->switch_usb_inflight_command;
      clear_switch_usb_wait(hid);
      hid->switch_usb_retry_count = 0;
      hid->switch_usb_init_state = command;
      const uint8_t slot = switch_usb_init_slot(hid);
      if (slot < MAX_USB_DEVICES) {
        usb_devices[slot].switch_init_state = command;
      }
      if (hid->switch_usb_sequence_step < sizeof(kSwitchUsbInitSequence) &&
          command == kSwitchUsbInitSequence[hid->switch_usb_sequence_step]) {
        hid->switch_usb_sequence_step++;
        if (hid->switch_usb_sequence_step < sizeof(kSwitchUsbInitSequence)) {
          queue_switch_usb_command(
              hid, kSwitchUsbInitSequence[hid->switch_usb_sequence_step]);
          hid->switch_usb_retry_at_ms =
              millis() + kSwitchUsbCommandGapMs;
        }
      }
    }
    return true;
  }

  if (hid->switch_usb_init_finished) {
    return false;
  }

  // Report 0x21 contains a state prefix, but during initialization it is an
  // acknowledgement envelope and must never claim a player lease or become
  // controller input. Match both the ACK bit and the exact subcommand ID.
  if (report[0] == kSwitchUsbSubcommandReply) {
    if (len >= 15 && hid->switch_usb_waiting_ack &&
        hid->switch_usb_expected_ack_report == kSwitchUsbSubcommandReply &&
        report[14] == hid->switch_usb_expected_ack_value) {
      const uint8_t command = hid->switch_usb_inflight_command;
      if ((report[13] & 0x80u) == 0) {
        if (command == kSwitchUsbReadFactoryCalib) {
          clear_switch_usb_wait(hid);
          hid->switch_usb_retry_count = 0;
          queue_switch_usb_command(hid, kSwitchUsbSetFullReport);
          hid->switch_usb_retry_at_ms = millis() + kSwitchUsbSubcommandGapMs;
        } else {
          retry_or_restart_switch_usb_command(hid, command);
        }
      } else {
        clear_switch_usb_wait(hid);
        hid->switch_usb_retry_count = 0;
        if (command == kSwitchUsbRequestInfo) {
          queue_switch_usb_command(hid, kSwitchUsbReadFactoryCalib);
          hid->switch_usb_retry_at_ms =
              millis() + kSwitchUsbSubcommandGapMs;
        } else if (command == kSwitchUsbReadFactoryCalib) {
          if (len >= 38 && report[15] == 0x3Du && report[16] == 0x60u &&
              report[17] == 0x00u && report[18] == 0x00u && report[19] >= 18u) {
            switchProParseFactoryCalibration(
                report + 20, report[19], hid->switch_stick_calib);
          }
          queue_switch_usb_command(hid, kSwitchUsbSetFullReport);
          hid->switch_usb_retry_at_ms =
              millis() + kSwitchUsbSubcommandGapMs;
        } else if (command == kSwitchUsbSetFullReport) {
          hid->switch_usb_init_state = 0x30;
          hid->switch_usb_waiting_input = true;
          hid->switch_usb_ack_deadline_ms =
              millis() + kSwitchUsbFirstInputTimeoutMs;
          const uint8_t slot = switch_usb_init_slot(hid);
          if (slot < MAX_USB_DEVICES) {
            usb_devices[slot].switch_init_pending = 0;
            usb_devices[slot].switch_init_state = 0x30;
          }
        }
      }
    }
    return true;
  }

  if (report[0] == 0x30 || report[0] == 0x3F) {
    // A still-powered controller can remain in input-report mode across an
    // RP2040 reboot. The first real input report is authoritative both for
    // that shortcut and for completion of a fresh initialization train.
    finish_switch_usb_init(hid);
    return false;
  }

  return true;
}
static bool process_switch_usb_feedback_report(
    hid_device_info_t* hid, const uint8_t* report, uint16_t len) {
  if (hid == nullptr || !is_switch_usb_init_controller(hid->ctrl_type) ||
      report == nullptr || len == 0 || report[0] != 0x21) {
    return false;
  }

  // Report 0x21 contains the 12-byte controller state followed by ACK and
  // subcommand ID. Consume all such protocol replies so NSO controllers never
  // decode them as buttons. Only 0x48 changes the vibration-enable state.
  if (len >= 15 && report[14] == 0x48) {
    const uint8_t slot = switch_usb_init_slot(hid);
    hid->switch_usb_rumble_enable_pending = false;
    if ((report[13] & 0x80u) != 0) {
      hid->switch_usb_rumble_enabled = true;
      if (slot < MAX_USB_DEVICES) {
        usb_devices[slot].switch_rumble_enabled = 1;
        usb_devices[slot].switch_rumble_enable_pending = 0;
        usb_devices[slot].switch_rumble_enable_ack_count++;
      }
    } else {
      hid->switch_usb_rumble_enabled = false;
      hid->switch_usb_rumble_retry_at_ms = millis() + 30u;
      if (slot < MAX_USB_DEVICES) {
        usb_devices[slot].switch_rumble_enabled = 0;
        usb_devices[slot].switch_rumble_enable_pending = 0;
        usb_devices[slot].switch_rumble_enable_fail_count++;
      }
    }
  }
  return true;
}

// Identify controller type from VID/PID
static controller_type_t identify_controller(uint16_t vid, uint16_t pid) {
  if (vid == VID_SONY) {
    if (pid == PID_PS3_CONTROLLER) return CTRL_TYPE_PS3;
    if (pid == PID_PS4_CONTROLLER || pid == PID_PS4_CONTROLLER_V2 || pid == PID_PS4_CONTROLLER_USB) return CTRL_TYPE_PS4;
    if (pid == PID_PS5_CONTROLLER || pid == PID_PS5_CONTROLLER_EDGE) return CTRL_TYPE_PS5;
    if (pid == PID_PS_CLASSIC) return CTRL_TYPE_PS_CLASSIC;
  }
  if (vid == VID_NINTENDO) {
    if (pid == PID_SWITCH_PRO) return CTRL_TYPE_SWITCH_PRO;
    if (pid == PID_SWITCH2_PRO) return CTRL_TYPE_SWITCH2_PRO;
    if (pid == PID_SWITCH_JOYCON_L || pid == PID_SWITCH_JOYCON_R || pid == PID_SWITCH_JOYCON_GRIP) return CTRL_TYPE_SWITCH_JOYCON;
    if (pid == PID_SNES_CONTROLLER || pid == PID_N64_CONTROLLER || pid == PID_GENESIS_CONTROLLER) return CTRL_TYPE_SWITCH_NSO;
  }
  if (vid == VID_SEGA && pid == PID_GENESIS_MINI) {
    return CTRL_TYPE_GENESIS_MINI;
  }
  if (inputusb_is_steam_controller_device(vid, pid)) {
    return CTRL_TYPE_STEAM_CONTROLLER;
  }
  return CTRL_TYPE_GENERIC_HID;
}

static uint8_t device_type_for_controller(controller_type_t type) {
  switch (type) {
    case CTRL_TYPE_PS3: return DEVICE_TYPE_PS3;
    case CTRL_TYPE_PS4: return DEVICE_TYPE_PS4;
    case CTRL_TYPE_PS5: return DEVICE_TYPE_PS5;
    case CTRL_TYPE_SWITCH_PRO:
    case CTRL_TYPE_SWITCH2_PRO:
    case CTRL_TYPE_SWITCH_JOYCON:
    case CTRL_TYPE_SWITCH_NSO:
      return DEVICE_TYPE_SWITCH;
    case CTRL_TYPE_PS_CLASSIC:
    case CTRL_TYPE_GENESIS_MINI:
    case CTRL_TYPE_SONIK_DINPUT:
      return DEVICE_TYPE_DIGITAL;
    case CTRL_TYPE_XINPUT:
      return DEVICE_TYPE_XINPUT;
    case CTRL_TYPE_8BITDO:
      return DEVICE_TYPE_8BITDO;
    case CTRL_TYPE_STEAM_CONTROLLER:
    case CTRL_TYPE_GENERIC_HID:
      return DEVICE_TYPE_DUALSTICK;
    case CTRL_TYPE_UNKNOWN:
    default:
      return DEVICE_TYPE_NONE;
  }
}

static void set_device_topology(uint8_t slot, uint8_t dev_addr, uint8_t instance) {
  if (slot >= MAX_USB_DEVICES) {
    return;
  }

  // Retain the physical path for diagnostics. It does not assign players.
  uint8_t reversePorts[3] = {};
  uint8_t depth = 0;
  uint8_t currentAddr = dev_addr;
  tuh_bus_info_t busInfo = {};
  while (currentAddr != 0 && depth < sizeof(reversePorts) &&
         tuh_bus_info_get(currentAddr, &busInfo) && busInfo.hub_addr != 0) {
    reversePorts[depth++] = busInfo.hub_port;
    currentAddr = busInfo.hub_addr;
  }

  uint32_t key = 0;
  if (depth == 0) {
    key = 0x80000000u;
  } else {
    for (uint8_t pathIndex = 0; pathIndex < depth; ++pathIndex) {
      const uint8_t port = reversePorts[depth - 1 - pathIndex];
      key |= static_cast<uint32_t>(port) << (24 - pathIndex * 8);
    }
  }
  key |= instance;

  usb_devices[slot].topology_root_port =
      depth ? reversePorts[depth - 1] : 0;
  usb_devices[slot].topology_depth = depth;
  usb_devices[slot].topology_key = key;
}

static bool kk2_mode_transition_active(uint8_t rootPort) {
  return rootPort >= 1 && rootPort <= 4 &&
         kk2_mode_transition_until_ms[rootPort] != 0 &&
         static_cast<uint32_t>(kk2_mode_transition_until_ms[rootPort] -
                               millis() - 1u) < kKk2ModeTransitionWindowMs;
}

static void remember_kk2_mode_transition(uint8_t rootPort) {
  if (rootPort >= 1 && rootPort <= 4) {
    kk2_mode_transition_until_ms[rootPort] =
        millis() + kKk2ModeTransitionWindowMs;
  }
}

static void classify_kk2_hid_display_identity(uint8_t slot) {
  if (slot >= MAX_USB_DEVICES) return;
  usb_input_device_t& device = usb_devices[slot];
  if (device.vid == 0x0079 && device.pid == 0x181C) {
    device.display_identity = USB_DISPLAY_IDENTITY_KK2P_ANDROID;
    remember_kk2_mode_transition(device.topology_root_port);
    return;
  }
  if (device.vid == 0x0079 && device.pid == 0x0122 &&
      device.bcd_device == 0x0109) {
    device.display_identity = USB_DISPLAY_IDENTITY_KK2P_DINPUT;
    remember_kk2_mode_transition(device.topology_root_port);
    return;
  }
  if (device.vid == VID_NINTENDO && device.pid == PID_SWITCH_PRO &&
      kk2_mode_transition_active(device.topology_root_port)) {
    device.display_identity = USB_DISPLAY_IDENTITY_KK2P_SWITCH;
  }
}

static void classify_kk2_xinput_display_identity(uint8_t slot,
                                                 uint8_t subtype = 0) {
  if (slot >= MAX_USB_DEVICES) return;
  usb_input_device_t& device = usb_devices[slot];
  if (device.vid == 0x045E && device.pid == 0x028E &&
      kk2_mode_transition_active(device.topology_root_port)) {
    device.display_identity = USB_DISPLAY_IDENTITY_KK2P_XINPUT;
  } else if (subtype == kXusbSubtypeWheel &&
             device.display_identity == USB_DISPLAY_IDENTITY_DEFAULT) {
    device.display_identity = USB_DISPLAY_IDENTITY_XINPUT_WHEEL;
  }
}

#if !defined(ADAPT_CAP_CONTROLLER_SLOT_PER_PORT)
// Find free device slot
static int find_free_device_slot(void) {
  for (int i = 0; i < MAX_USB_DEVICES; i++) {
    if (usb_devices[i].dev_addr == 0 && !hid_devices[i].mounted) {
      return i;
    }
  }
  return -1;
}

// A Steam Controller dongle has an interface for each of four pads. The last
// idle one makes room for another device. Leave it eligible for the mounted
// scan so it can report again when a slot opens, without unplugging the dongle.
static int release_idle_steam_dongle_slot(uint8_t dev_addr) {
  int idle = -1;
  for (int i = 0; i < MAX_USB_DEVICES; i++) {
    const hid_device_info_t& hid = hid_devices[i];
    if (hid.mounted && hid.dev_addr != dev_addr &&
        hid.vid == kSteamControllerVid && hid.pid == kSteamControllerDonglePid &&
        !usb_devices[i].connected &&
        (idle < 0 || hid.instance > hid_devices[idle].instance)) {
      idle = i;
    }
  }
  if (idle >= 0) {
    clear_usb_device_slot(static_cast<uint8_t>(idle));
  }
  return idle;
}
#endif

// The slot a newly mounted device gets, -1 for none.
static int slot_for_new_device(uint8_t dev_addr, bool allow_steam_eviction = true) {
#if defined(ADAPT_CAP_CONTROLLER_SLOT_PER_PORT)
  (void)allow_steam_eviction;
  // Each receptacle is one player's. A second pad on it, or one the hub does
  // not place on either receptacle, gets no slot rather than the other player's.
  const uint8_t port = onboard_hub_port(dev_addr);
  const int slot = port == ADAPT_USB_HOST_LEFT_ROOT_PORT ? 0
      : port == ADAPT_USB_HOST_RIGHT_ROOT_PORT ? 1 : -1;
  return slot >= 0 && usb_devices[slot].dev_addr == 0 && !hid_devices[slot].mounted ? slot : -1;
#else
  const int slot = find_free_device_slot();
  if (slot >= 0 || !allow_steam_eviction) return slot;
  return release_idle_steam_dongle_slot(dev_addr);
#endif
}

// The controls of an Xbox-type pad are on its Xbox interface. TinyUSB counts a
// pad's HID interfaces from 0 as well, so one beside it would take over the
// pad's slot before its start-up command, or a second player.
static bool device_has_xbox_interface(uint8_t dev_addr) {
  for (int i = 0; i < MAX_USB_DEVICES; i++) {
    if (usb_devices[i].dev_addr == dev_addr && !hid_devices[i].mounted &&
        usb_devices[i].report.CONFIG.DEVICE_TYPE == DEVICE_TYPE_XINPUT) {
      return true;
    }
  }
  return false;
}

static void drop_hid_interfaces_beside_xbox(uint8_t dev_addr) {
  for (int i = 0; i < MAX_USB_DEVICES; i++) {
    if (hid_devices[i].mounted && hid_devices[i].dev_addr == dev_addr) {
      rejected_hid_interfaces.reject(dev_addr, hid_devices[i].instance);
      clear_usb_device_slot(static_cast<uint8_t>(i));
    }
  }
}

// Find device by address
static int find_device_by_addr(uint8_t dev_addr, uint8_t instance) {
  for (int i = 0; i < MAX_USB_DEVICES; i++) {
    if ((usb_devices[i].dev_addr != 0 || hid_devices[i].mounted) &&
        ((usb_devices[i].dev_addr == dev_addr &&
          usb_devices[i].instance == instance) ||
         (hid_devices[i].dev_addr == dev_addr &&
          hid_devices[i].instance == instance))) {
      return i;
    }
  }
  return -1;
}

// Find HID device info by address
static hid_device_info_t* find_hid_device(uint8_t dev_addr, uint8_t instance) {
  for (int i = 0; i < MAX_USB_DEVICES; i++) {
    if (hid_devices[i].mounted &&
        hid_devices[i].dev_addr == dev_addr &&
        hid_devices[i].instance == instance) {
      return &hid_devices[i];
    }
  }
  return NULL;
}

static uint8_t sanitize_bluetooth_controller_type(uint8_t controller_type) {
  if (controller_type > BLUETOOTH_CONTROLLER_TYPE_MAX_KNOWN) {
    return BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
  }
  return controller_type;
}

static controller_type_t controller_type_from_bluetooth_data(const BluetoothUsbHidDeviceData* data) {
  if (data && data->vid_pid_valid) {
    const controller_type_t usbType = identify_controller(data->vid, data->pid);
    if (usbType != CTRL_TYPE_GENERIC_HID) {
      return usbType;
    }
  }

  const uint8_t controllerType =
      data ? sanitize_bluetooth_controller_type(data->controller_type) : bluetooth_controller_type_hint;
  switch (controllerType) {
    case BLUETOOTH_CONTROLLER_TYPE_DUALSHOCK3:
      return CTRL_TYPE_PS3;
    case BLUETOOTH_CONTROLLER_TYPE_DUALSENSE:
      return CTRL_TYPE_PS5;
    case BLUETOOTH_CONTROLLER_TYPE_DUALSHOCK4:
      return CTRL_TYPE_PS4;
    case BLUETOOTH_CONTROLLER_TYPE_8BITDO:
      return CTRL_TYPE_8BITDO;
    case BLUETOOTH_CONTROLLER_TYPE_GENERIC:
    case BLUETOOTH_CONTROLLER_TYPE_UNKNOWN:
    default:
      return CTRL_TYPE_GENERIC_HID;
  }
}

static void apply_bluetooth_device_metadata(int slot,
                                            uint8_t dev_addr,
                                            uint8_t idx,
                                            const BluetoothUsbHidDeviceData* data) {
  if (slot < 0 || slot >= MAX_USB_DEVICES) {
    return;
  }

  const uint8_t incomingControllerType =
      data ? sanitize_bluetooth_controller_type(data->controller_type) : BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
  if (incomingControllerType != BLUETOOTH_CONTROLLER_TYPE_UNKNOWN) {
    bluetooth_controller_type_hint = incomingControllerType;
    bluetooth_hid_last_controller_type = incomingControllerType;
  } else if (bluetooth_hid_last_controller_type != BLUETOOTH_CONTROLLER_TYPE_UNKNOWN) {
    bluetooth_controller_type_hint = bluetooth_hid_last_controller_type;
  } else {
    bluetooth_controller_type_hint = BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
  }
  const controller_type_t controllerType = controller_type_from_bluetooth_data(data);
  UsbDeviceReportWrite write(static_cast<uint8_t>(slot));
  usb_devices[slot].dev_addr = dev_addr;
  usb_devices[slot].instance = idx;
  usb_devices[slot].bluetooth_controller_type = bluetooth_controller_type_hint;
  usb_devices[slot].vid = (data && data->vid_pid_valid) ? data->vid : 0;
  usb_devices[slot].pid = (data && data->vid_pid_valid) ? data->pid : 0;
  if (usb_devices[slot].report.CONFIG.DEVICE_TYPE == DEVICE_TYPE_NONE) {
    usb_devices[slot].report.CONFIG.DEVICE_TYPE = device_type_for_controller(controllerType);
  } else if (controllerType == CTRL_TYPE_PS3 ||
             controllerType == CTRL_TYPE_PS4 ||
             controllerType == CTRL_TYPE_PS5) {
    usb_devices[slot].report.CONFIG.DEVICE_TYPE = device_type_for_controller(controllerType);
  }
  usb_devices[slot].report.CONFIG.HAS_BTN_HOME = 1;
  usb_devices[slot].report.CONFIG.HAS_ANALOG_TRIGGERS = 1;
}

static void clear_bluetooth_hid_device_slot(int slot) {
  if (slot < 0 || slot >= MAX_USB_DEVICES) {
    return;
  }
  if (usb_devices[slot].connected && usb_device_count > 0) {
    usb_device_count--;
  }
  UsbDeviceReportWrite write(static_cast<uint8_t>(slot));
  usb_devices[slot].connected = false;
  usb_devices[slot].bluetooth_controller_type = BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
  memset(&usb_devices[slot].report, 0, sizeof(usb_devices[slot].report));
  bluetooth_hid_slot = -1;
  bluetooth_controller_type_hint = BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
  bluetooth_hid_last_controller_type = BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
  bluetooth_hid_last_report_ms = 0;
}

static int ensure_bluetooth_hid_device(uint8_t dev_addr,
                                       uint8_t idx,
                                       const BluetoothUsbHidDeviceData* data) {
  if (bluetooth_hid_slot >= 0 &&
      bluetooth_hid_slot < MAX_USB_DEVICES &&
      usb_devices[bluetooth_hid_slot].dev_addr != 0) {
    apply_bluetooth_device_metadata(bluetooth_hid_slot, dev_addr, idx, data);
    return bluetooth_hid_slot;
  }

  int slot = slot_for_new_device(dev_addr);
  if (slot < 0) {
    return -1;
  }

  bluetooth_hid_slot = slot;
  UsbDeviceReportWrite write(static_cast<uint8_t>(slot));
  usb_devices[slot].connected = false;
  usb_devices[slot].dev_addr = dev_addr;
  usb_devices[slot].instance = idx;
  usb_devices[slot].bluetooth_controller_type =
      data ? sanitize_bluetooth_controller_type(data->controller_type) : BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
  usb_devices[slot].vid = (data && data->vid_pid_valid) ? data->vid : 0;
  usb_devices[slot].pid = (data && data->vid_pid_valid) ? data->pid : 0;
  memset(&usb_devices[slot].report, 0, sizeof(usb_devices[slot].report));
  apply_bluetooth_device_metadata(slot, dev_addr, idx, data);
  set_device_topology(slot, dev_addr, idx);
  usb_device_count++;
  return bluetooth_hid_slot;
}

// Initialize USB host
void input_usb_setup(void) {
  // Core 0, before the USB host starts: a flash-held SDL table is checked once
  // here, and core 1 only reads it afterwards.
  sdlGameControllerDbInit();
  memset(usb_devices, 0, sizeof(usb_devices));
  memset(usb_input_report_rate_states, 0,
         sizeof(usb_input_report_rate_states));
  __atomic_store_n(&usb_input_report_rate_started_us, micros(),
                   __ATOMIC_RELAXED);
  __atomic_store_n(&usb_input_report_rate_generation, 1u,
                   __ATOMIC_RELEASE);
  memset(hid_report_last_polled_at_ms, 0,
         sizeof(hid_report_last_polled_at_ms));
  memset(hid_devices, 0, sizeof(hid_devices));
  memset(usb_device_addr_counted, 0, sizeof(usb_device_addr_counted));
  memset(xusb_last_rumble_left, 0, sizeof(xusb_last_rumble_left));
  memset(xusb_last_rumble_right, 0, sizeof(xusb_last_rumble_right));
  memset(xusb_pending_rumble_left, 0, sizeof(xusb_pending_rumble_left));
  memset(xusb_pending_rumble_right, 0, sizeof(xusb_pending_rumble_right));
  memset(xusb_rumble_initialized, 0, sizeof(xusb_rumble_initialized));
  memset(xusb_rumble_dirty, 0, sizeof(xusb_rumble_dirty));
  memset(xusb_init_phase, 0, sizeof(xusb_init_phase));
  memset(ps4_pending_rumble_left, 0, sizeof(ps4_pending_rumble_left));
  memset(ps4_pending_rumble_right, 0, sizeof(ps4_pending_rumble_right));
  memset(ps4_last_rumble_left, 0, sizeof(ps4_last_rumble_left));
  memset(ps4_last_rumble_right, 0, sizeof(ps4_last_rumble_right));
  memset(ps4_rumble_initialized, 0, sizeof(ps4_rumble_initialized));
  memset(ps4_rumble_dirty, 0, sizeof(ps4_rumble_dirty));
  memset(dualsense_led_ownership_initialized, 0,
         sizeof(dualsense_led_ownership_initialized));
  memset(ps4_pending_led_r, 0, sizeof(ps4_pending_led_r));
  memset(ps4_pending_led_g, 0, sizeof(ps4_pending_led_g));
  memset(ps4_pending_led_b, 0, sizeof(ps4_pending_led_b));
  memset(ps4_pending_player_leds, 0, sizeof(ps4_pending_player_leds));
  memset(ps4_last_led_r, 0, sizeof(ps4_last_led_r));
  memset(ps4_last_led_g, 0, sizeof(ps4_last_led_g));
  memset(ps4_last_led_b, 0, sizeof(ps4_last_led_b));
  memset(ps4_last_player_leds, 0, sizeof(ps4_last_player_leds));
  memset(ps3_control_transfer_pending, 0,
         sizeof(ps3_control_transfer_pending));
  memset(ps3_control_payload, 0, sizeof(ps3_control_payload));
  memset(ps3_pair_transfer_pending, 0, sizeof(ps3_pair_transfer_pending));
  memset(ps3_pair_verify_transfer_pending, 0,
         sizeof(ps3_pair_verify_transfer_pending));
  memset((void*)ps3_pair_request_pending, 0,
         sizeof(ps3_pair_request_pending));
  memset((void*)ps3_pair_verify_request_pending, 0,
         sizeof(ps3_pair_verify_request_pending));
  memset((void*)ps3_pair_verified, 0, sizeof(ps3_pair_verified));
  memset(ps3_pair_retry_at_ms, 0, sizeof(ps3_pair_retry_at_ms));
  memset(ps3_pair_payload, 0, sizeof(ps3_pair_payload));
  memset(ps3_pair_readback, 0, sizeof(ps3_pair_readback));
  memset(ps3_pair_host_address, 0, sizeof(ps3_pair_host_address));
  memset(switch_pending_rumble_left, 0,
         sizeof(switch_pending_rumble_left));
  memset(switch_pending_rumble_right, 0,
         sizeof(switch_pending_rumble_right));
  memset(switch_last_rumble_left, 0, sizeof(switch_last_rumble_left));
  memset(switch_last_rumble_right, 0, sizeof(switch_last_rumble_right));
  memset(switch_rumble_initialized, 0, sizeof(switch_rumble_initialized));
  memset(switch_rumble_dirty, 0, sizeof(switch_rumble_dirty));
  memset(switch_rumble_last_sent_ms, 0,
         sizeof(switch_rumble_last_sent_ms));
  memset(usb_report_sequence, 0, sizeof(usb_report_sequence));
  memset((void*)generic_hid_reapply_pending, 0,
         sizeof(generic_hid_reapply_pending));
  memset(sony_identity_retry, 0, sizeof(sony_identity_retry));
  memset(ds3_enable_retry, 0, sizeof(ds3_enable_retry));
  for (uint8_t i = 0; i < MAX_USB_DEVICES; ++i) {
    steam_controller_state[i].reset();
  }
  memset(steam_feature_payload, 0, sizeof(steam_feature_payload));
  steam_feature_inflight_dev_addr = 0;
  steam_feature_inflight_since_ms = 0;
  gc_adapter.reset();
  __atomic_store_n(&gc_adapter_report_rearm_pending, false, __ATOMIC_RELEASE);
  rejected_hid_interfaces.clear();
  for (uint8_t i = 0; i < MAX_USB_DEVICES; ++i) {
    usb_logical_player[i] = i;
    xusb_led_sent_player[i] = usb_host_input_retry::kXusbLedNotSent;
  }
  usb_device_count = 0;
  next_connection_order = 1;
  bluetooth_hid_slot = -1;
  bluetooth_controller_type_hint = BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
  bluetooth_hid_last_controller_type = BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
  bluetooth_hid_last_report_ms = 0;
  usb_input_debug = {};
  #ifndef DEFER_USB_INPUT_HOST_START
  usb_host_service_request_start();
  #endif
}

// Called by the input poll on core0. PIO-USB host tasking, and every write to
// a controller report, runs on core1 (inputusb_scan_mounted_devices()).
void input_usb_loop(void) {
}

// Core1: drop a Bluetooth HID source that stopped reporting.
static void reap_stale_bluetooth_hid_device(void) {
  if (bluetooth_hid_slot >= 0 &&
      bluetooth_hid_slot < MAX_USB_DEVICES &&
      usb_devices[bluetooth_hid_slot].connected &&
      bluetooth_hid_last_report_ms != 0 &&
      (millis() - bluetooth_hid_last_report_ms) >= kBluetoothHidStaleDisconnectMs) {
    clear_bluetooth_hid_device_slot(bluetooth_hid_slot);
    usb_input_debug.hid_umount_count++;
  }
}

// Set rumble
void input_usb_set_rumble(uint8_t device_index, uint8_t left, uint8_t right) {
  if (device_index >= MAX_USB_DEVICES || !usb_devices[device_index].connected) return;
  if (gc_adapter.requestRumbleForSlot(device_index, left != 0 || right != 0)) {
    return;
  }
#if defined(ENABLE_USB_XINPUT_HOST) || defined(ENABLE_USB_XINPUT_AUTH_HOST)
  if (usb_devices[device_index].report.CONFIG.DEVICE_TYPE == DEVICE_TYPE_XINPUT ||
      usb_devices[device_index].report.CONFIG.DEVICE_TYPE == DEVICE_TYPE_XID) {
    if (xusb_pending_rumble_left[device_index] != left ||
        xusb_pending_rumble_right[device_index] != right ||
        !xusb_rumble_initialized[device_index]) {
      xusb_pending_rumble_left[device_index] = left;
      xusb_pending_rumble_right[device_index] = right;
      xusb_rumble_dirty[device_index] = true;
    }
    return;
  }
#endif
  const uint8_t deviceType = usb_devices[device_index].report.CONFIG.DEVICE_TYPE;
  if (deviceType == DEVICE_TYPE_SWITCH) {
    if (switch_pending_rumble_left[device_index] != left ||
        switch_pending_rumble_right[device_index] != right ||
        !switch_rumble_initialized[device_index]) {
      switch_pending_rumble_left[device_index] = left;
      switch_pending_rumble_right[device_index] = right;
      switch_rumble_dirty[device_index] = true;
    }
    return;
  }
  if (deviceType == DEVICE_TYPE_PS3 || deviceType == DEVICE_TYPE_PS4 ||
      deviceType == DEVICE_TYPE_PS5) {
    const uint8_t logical = usb_logical_player[device_index];
    const bool showPlayer = logical != CONTROLLER_FEEDBACK_NO_PLAYER;
    ControllerFeedbackColor color = showPlayer
        ? controllerFeedbackColorForPlayer(logical) : ControllerFeedbackColor{};
    uint8_t playerLeds = showPlayer ? controllerFeedbackPlayerLedMask(logical) : 0;
    if (deviceType == DEVICE_TYPE_PS5) {
      const uint8_t dualSensePolicy =
          controllerFeedbackDualSenseLedPolicy();
      if ((dualSensePolicy & DUALSENSE_LED_LIGHTBAR) == 0) {
        color = {0, 0, 0};
      }
      if ((dualSensePolicy & DUALSENSE_LED_PLAYER) == 0) {
        playerLeds = 0;
      }
    }
    if (ps4_pending_rumble_left[device_index] != left ||
        ps4_pending_rumble_right[device_index] != right ||
        ps4_pending_led_r[device_index] != color.r ||
        ps4_pending_led_g[device_index] != color.g ||
        ps4_pending_led_b[device_index] != color.b ||
        ps4_pending_player_leds[device_index] != playerLeds ||
        !ps4_rumble_initialized[device_index]) {
      ps4_pending_rumble_left[device_index] = left;
      ps4_pending_rumble_right[device_index] = right;
      ps4_pending_led_r[device_index] = color.r;
      ps4_pending_led_g[device_index] = color.g;
      ps4_pending_led_b[device_index] = color.b;
      ps4_pending_player_leds[device_index] = playerLeds;
      ps4_rumble_dirty[device_index] = true;
    }
    return;
  }
  // Generic HID output reports require per-controller mappings.
  (void)left;
  (void)right;
}

void input_usb_set_logical_player_for_device(uint8_t deviceIndex,
                                             uint8_t logicalPlayer) {
  if (deviceIndex >= MAX_USB_DEVICES) return;
  usb_logical_player[deviceIndex] = logicalPlayer < MAX_USB_DEVICES ||
      logicalPlayer == CONTROLLER_FEEDBACK_NO_PLAYER
      ? logicalPlayer
      : deviceIndex;
}

bool inputusb_queue_ds3_pairing(const uint8_t hostAddress[6]) {
  if (hostAddress == nullptr) {
    return false;
  }

  bool queued = false;
  memcpy(ps3_pair_host_address, hostAddress,
         sizeof(ps3_pair_host_address));
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    if (hid_devices[slot].mounted &&
        hid_devices[slot].ctrl_type == CTRL_TYPE_PS3) {
      ps3_pair_request_pending[slot] = true;
      ps3_pair_verify_request_pending[slot] = false;
      ps3_pair_verified[slot] = false;
      ps3_pair_retry_at_ms[slot] = 0;
      memset(ps3_pair_readback[slot], 0, sizeof(ps3_pair_readback[slot]));
      queued = true;
    }
  }
  return queued;
}

bool inputusb_has_wired_ds3() {
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    if (hid_devices[slot].mounted &&
        hid_devices[slot].ctrl_type == CTRL_TYPE_PS3) {
      return true;
    }
  }
  return false;
}

bool inputusb_ds3_pairing_verified(const uint8_t hostAddress[6]) {
  if (hostAddress == nullptr ||
      memcmp(hostAddress, ps3_pair_host_address,
             sizeof(ps3_pair_host_address)) != 0) {
    return false;
  }
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    if (hid_devices[slot].mounted &&
        hid_devices[slot].ctrl_type == CTRL_TYPE_PS3 &&
        ps3_pair_verified[slot]) {
      return true;
    }
  }
  return false;
}

// Get device by index
usb_input_device_t* get_usb_device(uint8_t device_index) {
  if (device_index >= MAX_USB_DEVICES) {
    static usb_input_device_t dummy = {0};
    return &dummy;
  }
  return &usb_devices[device_index];
}

const char* inputusb_device_display_name(uint8_t device_index) {
  if (device_index >= MAX_USB_DEVICES) {
    return nullptr;
  }
  switch (usb_devices[device_index].display_identity) {
    case USB_DISPLAY_IDENTITY_KK2P_ANDROID:
      return "GK KK2P-A";
    case USB_DISPLAY_IDENTITY_KK2P_DINPUT:
      return "GK KK2P-D";
    case USB_DISPLAY_IDENTITY_KK2P_XINPUT:
      return "GK KK2P-X";
    case USB_DISPLAY_IDENTITY_KK2P_SWITCH:
      return "GK KK2P-S";
    case USB_DISPLAY_IDENTITY_GC_WIRED:
      return "GameCube";
    case USB_DISPLAY_IDENTITY_GC_WAVEBIRD:
      return "WaveBird";
    case USB_DISPLAY_IDENTITY_XINPUT_WHEEL:
      if (const char* wheelName = usbWheelKnownDisplayName(
              usb_devices[device_index].vid, usb_devices[device_index].pid)) {
        return wheelName;
      }
      return "XInput Whl";
    default:
      break;
  }
  if (const char* wheelName = usbWheelKnownDisplayName(
          usb_devices[device_index].vid, usb_devices[device_index].pid)) {
    return wheelName;
  }
  const hid_device_info_t& hid = hid_devices[device_index];
  if (!hid.mounted) {
    return nullptr;
  }
  const HidMappingProfileKey& key = hid.mapping_key;
  if (key.descriptor_crc32 == 0x410ADC2Fu && key.vid == 0x0079 &&
      key.pid == 0x0122 && key.bcd_device == 0x0109 && key.report_id == 0) {
    return "GK KK2P-D";
  }
  if (const char* steamName =
          inputusb_steam_controller_device_name(key.vid, key.pid)) {
    return steamName;
  }
#if defined(ADAPT_FEATURE_DAPTOR_D9)
  if (const char* d9Name = hidDaptorD9ControllerName(key)) {
    return d9Name;
  }
#endif
  if (const char* sdlName =
          sdlGameControllerDbName(key.vid, key.pid, key.bcd_device)) {
    return sdlName;
  }
  if ((hid.mapping_profile.flags & HID_MAPPING_PROFILE_LAYOUT_CLASSIFIED) != 0 &&
      hidMappingControllerStyle(hid.mapping_profile.layout) ==
          HID_MAPPING_LAYOUT_RACING_WHEEL) {
    return "USB Wheel";
  }
  return nullptr;
}

bool inputusb_device_is_wheel(uint8_t device_index) {
  if (device_index >= MAX_USB_DEVICES || !usb_devices[device_index].connected) {
    return false;
  }
  const usb_input_device_t& device = usb_devices[device_index];
  if (device.display_identity == USB_DISPLAY_IDENTITY_XINPUT_WHEEL ||
      usbIsKnownWheelVidPid(device.vid, device.pid)) {
    return true;
  }
  const hid_device_info_t& hid = hid_devices[device_index];
  return hid.mounted &&
         (hid.mapping_profile.flags & HID_MAPPING_PROFILE_LAYOUT_CLASSIFIED) != 0 &&
         hidMappingControllerStyle(hid.mapping_profile.layout) ==
             HID_MAPPING_LAYOUT_RACING_WHEEL;
}

bool inputusb_device_identity(uint8_t device_index,
                              usb_input_device_identity_t* identity) {
  if (identity == nullptr) return false;
  memset(identity, 0, sizeof(*identity));
  if (device_index >= MAX_USB_DEVICES) return false;
  const usb_input_device_t& device = usb_devices[device_index];
  identity->attached = device.dev_addr != 0;
  identity->input_active = device.connected;
  identity->vid = device.vid;
  identity->pid = device.pid;
  identity->bcd_device = device.bcd_device;
#if defined(ADAPT_PRIMARY_EGRESS_DB15)
  identity->connection_order = device.connection_order;
#endif
  identity->display_name = inputusb_device_display_name(device_index);
  return identity->attached;
}

bool inputusb_copy_device_report(uint8_t device_index,
                                 usb_input_report_t* report,
                                 uint32_t* mapping_revision) {
  if (device_index >= MAX_USB_DEVICES || report == nullptr) return false;
  const usb_input_device_t& device = usb_devices[device_index];
  uint32_t revision = 0;
  const bool copied = usb_report_snapshot::read(
      &usb_report_sequence[device_index], [&]() {
        memcpy(report, (const void*)&device.report, sizeof(*report));
        revision = device.mapping_revision;
      });
  if (copied && mapping_revision != nullptr) *mapping_revision = revision;
  return copied;
}

bool inputusb_device_button_state(uint8_t device_index, uint32_t* buttons) {
  if (buttons == nullptr) return false;
  *buttons = 0;
  if (device_index >= MAX_USB_DEVICES || !usb_devices[device_index].connected) {
    return false;
  }

  const usb_input_report_t& report = usb_devices[device_index].report;
  uint32_t state = 0;
  if (report.A) state |= INPUT_A;
  if (report.B) state |= INPUT_B;
  if (report.X) state |= INPUT_X;
  if (report.Y) state |= INPUT_Y;
  if (report.L1) state |= INPUT_L1;
  if (report.R1) state |= INPUT_R1;
  if (report.L2) state |= INPUT_L2;
  if (report.R2) state |= INPUT_R2;
  if (report.L3) state |= INPUT_L3;
  if (report.R3) state |= INPUT_R3;
  if (report.START) state |= INPUT_START;
  if (report.SELECT) state |= INPUT_SELECT;
  if (report.HOME) state |= INPUT_HOME;
  if (report.CAPTURE) state |= INPUT_CAPTURE;
  state |= static_cast<uint32_t>(report.reserved_btns) << 14;
  if (report.PAD_U) state |= INPUT_PAD_U;
  if (report.PAD_D) state |= INPUT_PAD_D;
  if (report.PAD_L) state |= INPUT_PAD_L;
  if (report.PAD_R) state |= INPUT_PAD_R;
  *buttons = state;
  return true;
}


// Convert analog precision
int32_t inputusb_convertAnalogPrecision(usb_analog_axis_t axis, uint8_t target_precision) {
  if (axis.precision == target_precision) return axis.value;
  if (axis.precision < target_precision) {
    return axis.value << (target_precision - axis.precision);
  } else {
    return axis.value >> (axis.precision - target_precision);
  }
}

// Parse hat switch to dpad
static void parse_hat_to_dpad(uint8_t hat, usb_input_report_t* report) {
  // Standard HID hat: 0=N, 1=NE, 2=E, 3=SE, 4=S, 5=SW, 6=W, 7=NW, 8+=center
  report->PAD_U = (hat == 0 || hat == 1 || hat == 7);
  report->PAD_R = (hat == 1 || hat == 2 || hat == 3);
  report->PAD_D = (hat == 3 || hat == 4 || hat == 5);
  report->PAD_L = (hat == 5 || hat == 6 || hat == 7);
}

//=============================================================================
// PS3 DualShock 3 Parser
//=============================================================================
static void parse_ps3_report(const uint8_t* data, uint16_t len, usb_input_report_t* out) {
  if (len < 49) return;  // PS3 report is 49 bytes

  // PS3 report format (after report ID 0x01):
  // Byte 0: always 0x00
  // Byte 1: always 0x00
  // Byte 2: Digital buttons 1 (Select, L3, R3, Start, DPad)
  // Byte 3: Digital buttons 2 (L2, R2, L1, R1, Triangle, Circle, Cross, Square)
  // Byte 4: PS button
  // Byte 5: always 0x00
  // Byte 6-9: Analog sticks (LX, LY, RX, RY) - 0x80 center
  // Byte 18-21: Analog triggers and buttons pressure

  uint8_t buttons1 = data[2];
  uint8_t buttons2 = data[3];
  uint8_t ps_btn = data[4];

  // Dpad
  out->PAD_U = (buttons1 >> 4) & 1;
  out->PAD_R = (buttons1 >> 5) & 1;
  out->PAD_D = (buttons1 >> 6) & 1;
  out->PAD_L = (buttons1 >> 7) & 1;

  // Face buttons (note: PS3 uses different bit order)
  out->X = (buttons2 >> 7) & 1;  // Square
  out->A = (buttons2 >> 6) & 1;  // Cross
  out->B = (buttons2 >> 5) & 1;  // Circle
  out->Y = (buttons2 >> 4) & 1;  // Triangle

  // Shoulders
  out->L1 = (buttons2 >> 2) & 1;
  out->R1 = (buttons2 >> 3) & 1;
  out->L2 = (buttons2 >> 0) & 1;
  out->R2 = (buttons2 >> 1) & 1;

  // Other buttons
  out->SELECT = (buttons1 >> 0) & 1;
  out->START = (buttons1 >> 3) & 1;
  out->L3 = (buttons1 >> 1) & 1;
  out->R3 = (buttons1 >> 2) & 1;
  out->HOME = ps_btn & 1;

  // Analog sticks (centered at 0x80)
  out->LX.value = (int32_t)data[6] - 128;
  out->LX.precision = 8;
  out->LY.value = (int32_t)data[7] - 128;
  out->LY.precision = 8;
  out->RX.value = (int32_t)data[8] - 128;
  out->RX.precision = 8;
  out->RY.value = (int32_t)data[9] - 128;
  out->RY.precision = 8;

  // Analog triggers (bytes 18-19)
  if (len >= 20) {
    out->CONFIG.HAS_ANALOG_TRIGGERS = 1;
    out->ANALOG_L2.value = data[18];
    out->ANALOG_L2.precision = 8;
    out->ANALOG_R2.value = data[19];
    out->ANALOG_R2.precision = 8;
  }

  out->CONFIG.DEVICE_TYPE = DEVICE_TYPE_PS3;
  out->CONFIG.HAS_BTN_HOME = 1;
}

static void parse_ps4_report_body(const uint8_t* d, uint16_t len, usb_input_report_t* out) {
  if (d == nullptr || len < 9) return;
  out->touch[0] = {};
  out->touch[1] = {};

  // Sticks
  out->LX.value = (int32_t)d[0] - 128;
  out->LX.precision = 8;
  out->LY.value = (int32_t)d[1] - 128;
  out->LY.precision = 8;
  out->RX.value = (int32_t)d[2] - 128;
  out->RX.precision = 8;
  out->RY.value = (int32_t)d[3] - 128;
  out->RY.precision = 8;

  // Hat switch (lower 4 bits of byte 4)
  uint8_t hat = d[4] & 0x0F;
  parse_hat_to_dpad(hat, out);

  // Buttons
  uint8_t btns1 = d[4] >> 4;  // Square, Cross, Circle, Triangle
  uint8_t btns2 = d[5];       // L1, R1, L2, R2, Share, Options, L3, R3
  uint8_t btns3 = d[6];       // PS, Touchpad

  out->X = (btns1 >> 0) & 1;  // Square
  out->A = (btns1 >> 1) & 1;  // Cross
  out->B = (btns1 >> 2) & 1;  // Circle
  out->Y = (btns1 >> 3) & 1;  // Triangle

  out->L1 = (btns2 >> 0) & 1;
  out->R1 = (btns2 >> 1) & 1;
  out->L2 = (btns2 >> 2) & 1;  // Digital L2
  out->R2 = (btns2 >> 3) & 1;  // Digital R2
  out->SELECT = (btns2 >> 4) & 1;  // Share
  out->START = (btns2 >> 5) & 1;   // Options
  out->L3 = (btns2 >> 6) & 1;
  out->R3 = (btns2 >> 7) & 1;

  out->HOME = (btns3 >> 0) & 1;     // PS button
  out->CAPTURE = (btns3 >> 1) & 1;  // Touchpad click

  // Analog triggers
  out->CONFIG.HAS_ANALOG_TRIGGERS = 1;
  out->ANALOG_L2.value = d[7];
  out->ANALOG_L2.precision = 8;
  out->ANALOG_R2.value = d[8];
  out->ANALOG_R2.precision = 8;

  out->CONFIG.DEVICE_TYPE = DEVICE_TYPE_PS4;
  out->CONFIG.HAS_BTN_HOME = 1;

  // The common DS4 body is 32 bytes, followed by a touch-report count and up
  // to four timestamped two-contact reports. Malformed counts fail closed.
  decodeDualShock4UsbTouch(d, len, out->touch);
}

//=============================================================================
// PS4 DualShock 4 Parser
//=============================================================================
static void parse_ps4_report(const uint8_t* data, uint16_t len,
                             usb_input_report_t* out) {
  if (data == nullptr || len < 9) return;

  // PS4 USB report format:
  // Byte 0: Report ID (0x01)
  // Byte 1: LX (0x00-0xFF, 0x80 center)
  // Byte 2: LY
  // Byte 3: RX
  // Byte 4: RY
  // Byte 5: Buttons + Hat (lower 4 bits = hat, upper 4 bits = buttons)
  // Byte 6: Buttons 2
  // Byte 7: Buttons 3 (L2/R2 digital + counter)
  // Byte 8: L2 analog
  // Byte 9: R2 analog

  const uint8_t* body = nullptr;
  uint16_t bodyLength = 0;
  if (!sonyUsbNumberedInputBody(data, len, body, bodyLength)) return;
  parse_ps4_report_body(body, bodyLength, out);
}

static void parse_ps4_bluetooth_report(const uint8_t* data, uint16_t len, usb_input_report_t* out) {
  if (data == nullptr || len < 2) return;

  // DS4 over Bluetooth wraps input in HIDP data report 0xA1, then uses either
  // reduced report 0x01 or full report 0x11. Full report 0x11 commonly has two
  // transport bytes before the USB-shaped stick/button body.
  uint16_t offset = 0;
  if (data[0] == 0x01) {
    offset = 1;
  } else if (data[0] >= 0x11 && data[0] <= 0x19) {
    offset = (len >= 12 && data[1] == 0xC0 && data[2] == 0x00) ? 3 : 2;
  } else {
    return;
  }

  if (len <= offset) return;
  parse_ps4_report_body(data + offset, static_cast<uint16_t>(len - offset), out);
}

static void parse_compact_ps_style_bluetooth_report(const uint8_t* data, uint16_t len, usb_input_report_t* out) {
  if (data == nullptr || len < 10 || data[0] != 0x01) return;

  // Some third-party pads advertise as "Wireless Controller" and emit the
  // compact DS4-style report 0x01, but they are not actually Sony devices.
  // Decode the useful gamepad state without forcing Sony identity/UX.
  parse_ps4_report_body(data + 1, static_cast<uint16_t>(len - 1), out);
  if (out->CONFIG.DEVICE_TYPE != DEVICE_TYPE_NONE) {
    out->CONFIG.DEVICE_TYPE = DEVICE_TYPE_DUALSTICK;
    out->CONFIG.HAS_BTN_HOME = 1;
  }
}

//=============================================================================
// PS5 DualSense Parser
//=============================================================================
static void parse_ps5_report_body(const uint8_t* d, uint16_t len, usb_input_report_t* out) {
  if (d == nullptr || len < 10) return;
  out->touch[0] = {};
  out->touch[1] = {};

  // Sticks
  out->LX.value = (int32_t)d[0] - 128;
  out->LX.precision = 8;
  out->LY.value = (int32_t)d[1] - 128;
  out->LY.precision = 8;
  out->RX.value = (int32_t)d[2] - 128;
  out->RX.precision = 8;
  out->RY.value = (int32_t)d[3] - 128;
  out->RY.precision = 8;

  // Analog triggers live before the button cluster in the shared DualSense
  // input body. USB report 0x01 starts with this body; BT report 0x31 has a
  // transport byte before it.
  out->CONFIG.HAS_ANALOG_TRIGGERS = 1;
  out->ANALOG_L2.value = d[4];
  out->ANALOG_L2.precision = 8;
  out->ANALOG_R2.value = d[5];
  out->ANALOG_R2.precision = 8;

  // Hat switch
  uint8_t hat = d[7] & 0x0F;
  parse_hat_to_dpad(hat, out);

  // Buttons
  uint8_t btns1 = d[7] >> 4;
  uint8_t btns2 = d[8];
  uint8_t btns3 = d[9];

  out->X = (btns1 >> 0) & 1;  // Square
  out->A = (btns1 >> 1) & 1;  // Cross
  out->B = (btns1 >> 2) & 1;  // Circle
  out->Y = (btns1 >> 3) & 1;  // Triangle

  out->L1 = (btns2 >> 0) & 1;
  out->R1 = (btns2 >> 1) & 1;
  out->L2 = (btns2 >> 2) & 1;
  out->R2 = (btns2 >> 3) & 1;
  out->SELECT = (btns2 >> 4) & 1;  // Create
  out->START = (btns2 >> 5) & 1;   // Options
  out->L3 = (btns2 >> 6) & 1;
  out->R3 = (btns2 >> 7) & 1;

  out->HOME = (btns3 >> 0) & 1;     // PS button
  out->CAPTURE = (btns3 >> 1) & 1;  // Touchpad/Mute

  out->CONFIG.DEVICE_TYPE = DEVICE_TYPE_PS5;
  out->CONFIG.HAS_BTN_HOME = 1;

  // DualSense keeps two current touch points at byte 32 of the common body.
  decodeDualSenseUsbTouch(d, len, out->touch);
}

static void parse_ps5_report(const uint8_t* data, uint16_t len,
                             usb_input_report_t* out) {
  if (data == nullptr || len < 10) return;

  const uint8_t* body = nullptr;
  uint16_t bodyLength = 0;
  if (!sonyUsbNumberedInputBody(data, len, body, bodyLength)) return;
  parse_ps5_report_body(body, bodyLength, out);
}

static bool is_hori_octa_pro(uint16_t vid, uint16_t pid) {
  return vid == VID_HORI &&
         (pid & 0xFFFDu) == PID_HORI_OCTA_PRO_PS5;
}

static void parse_ps5_bluetooth_report(const uint8_t* data, uint16_t len, usb_input_report_t* out) {
  if (data == nullptr || len < 12) return;

  // DualSense over Bluetooth uses report 0x31. Byte 1 is a BT transport/tag
  // byte; the normal DualSense input body begins at byte 2.
  if (data[0] != 0x31) return;
  parse_ps5_report_body(data + 2, static_cast<uint16_t>(len - 2), out);
}

//=============================================================================
// Nintendo Switch Pro Controller Parser
//=============================================================================
static uint16_t switch_axis12_x(const uint8_t* data) {
  return (uint16_t)data[0] | (((uint16_t)data[1] & 0x0F) << 8);
}

static uint16_t switch_axis12_y(const uint8_t* data) {
  return ((uint16_t)data[1] >> 4) | ((uint16_t)data[2] << 4);
}

static void parse_switch_full_report(
    const uint8_t* data, uint16_t len, const SwitchProStickCalibration& calib,
    usb_input_report_t* out) {
  if (len < 12 || data[0] != 0x30) return;

  const uint8_t buttons0 = data[3];
  const uint8_t buttons1 = data[4];
  const uint8_t buttons2 = data[5];

  // Neutral modern-pad layout is positional: A south, B east, X west,
  // Y north. Nintendo's printed labels are deliberately translated here.
  out->X = (buttons0 >> 0) & 1;  // Nintendo Y, west
  out->Y = (buttons0 >> 1) & 1;  // Nintendo X, north
  out->A = (buttons0 >> 2) & 1;  // Nintendo B, south
  out->B = (buttons0 >> 3) & 1;  // Nintendo A, east
  out->R1 = (buttons0 >> 6) & 1;
  out->R2 = (buttons0 >> 7) & 1;

  out->SELECT = (buttons1 >> 0) & 1;  // Minus
  out->START = (buttons1 >> 1) & 1;   // Plus
  out->R3 = (buttons1 >> 2) & 1;
  out->L3 = (buttons1 >> 3) & 1;
  out->HOME = (buttons1 >> 4) & 1;
  out->CAPTURE = (buttons1 >> 5) & 1;

  out->PAD_D = (buttons2 >> 0) & 1;
  out->PAD_U = (buttons2 >> 1) & 1;
  out->PAD_R = (buttons2 >> 2) & 1;
  out->PAD_L = (buttons2 >> 3) & 1;
  out->L1 = (buttons2 >> 6) & 1;
  out->L2 = (buttons2 >> 7) & 1;

  const uint16_t lx = switch_axis12_x(&data[6]);
  const uint16_t ly = switch_axis12_y(&data[6]);
  const uint16_t rx = switch_axis12_x(&data[9]);
  const uint16_t ry = switch_axis12_y(&data[9]);
  const bool rightStickAbsent =
      data[9] == 0 && data[10] == 0 && data[11] == 0;

  out->LX.value = switchProScaleAxis(lx, calib.lx, false);
  out->LX.precision = 16;
  out->LY.value = switchProScaleAxis(ly, calib.ly, true);
  out->LY.precision = 16;
  out->RX.value = rightStickAbsent ? 0 : switchProScaleAxis(rx, calib.rx, false);
  out->RX.precision = rightStickAbsent ? 0 : 16;
  out->RY.value = rightStickAbsent ? 0 : switchProScaleAxis(ry, calib.ry, true);
  out->RY.precision = rightStickAbsent ? 0 : 16;

  out->CONFIG.DEVICE_TYPE = DEVICE_TYPE_SWITCH;
  out->CONFIG.HAS_BTN_HOME = 1;
}

static void parse_switch_pro_report(
    const uint8_t* data, uint16_t len, const SwitchProStickCalibration& calib,
    usb_input_report_t* out) {
  if (len < 12 || (data[0] != 0x30 && data[0] != 0x3F)) return;

  if (data[0] == 0x30) {
    parse_switch_full_report(data, len, calib, out);
    return;
  }

  // Switch Pro Controller USB report format (standard HID mode):
  // Byte 0: Report ID (usually 0x30 for full report, 0x3F for simple)
  // Simple HID mode (0x3F or after init):
  // Byte 1-2: Buttons
  // Byte 3: Hat
  // Byte 4-7: Sticks (LX, LY, RX, RY)

  int offset = 0;
  if (data[0] == 0x30 || data[0] == 0x3F) offset = 1;

  const uint8_t* d = data + offset;

  // Buttons (2 bytes)
  uint16_t buttons = d[0] | (d[1] << 8);

  // Translate Nintendo labels into the same positional neutral layout used
  // by PlayStation and Xbox controllers.
  out->X = (buttons >> 0) & 1;  // Nintendo Y, west
  out->A = (buttons >> 1) & 1;  // Nintendo B, south
  out->B = (buttons >> 2) & 1;  // Nintendo A, east
  out->Y = (buttons >> 3) & 1;  // Nintendo X, north
  out->L1 = (buttons >> 4) & 1;
  out->R1 = (buttons >> 5) & 1;
  out->L2 = (buttons >> 6) & 1;   // ZL
  out->R2 = (buttons >> 7) & 1;   // ZR
  out->SELECT = (buttons >> 8) & 1;  // Minus
  out->START = (buttons >> 9) & 1;   // Plus
  out->L3 = (buttons >> 10) & 1;
  out->R3 = (buttons >> 11) & 1;
  out->HOME = (buttons >> 12) & 1;
  out->CAPTURE = (buttons >> 13) & 1;

  // Hat switch
  uint8_t hat = d[2];
  parse_hat_to_dpad(hat, out);

  // Sticks (centered at 128)
  out->LX.value = (int32_t)d[3] - 128;
  out->LX.precision = 8;
  out->LY.value = (int32_t)d[4] - 128;
  out->LY.precision = 8;
  out->RX.value = (int32_t)d[5] - 128;
  out->RX.precision = 8;
  out->RY.value = (int32_t)d[6] - 128;
  out->RY.precision = 8;

  out->CONFIG.DEVICE_TYPE = DEVICE_TYPE_SWITCH;
  out->CONFIG.HAS_BTN_HOME = 1;
}

static int32_t axis16_centered(const uint8_t* data) {
  const uint16_t value = (uint16_t)data[0] | ((uint16_t)data[1] << 8);
  return (int32_t)value - 32768;
}

static void parse_switch_bt_compact_report(const uint8_t* data, uint16_t len, usb_input_report_t* out) {
  if (data == nullptr || len < 12 || data[0] != 0x3F) return;

  // GameSir/Switch-mode BT pads can use a compact report that looks like
  // Switch simple HID but uses its own face-bit order and 16-bit axes:
  // report, buttons[2], hat, LX[2], LY[2], RX[2], RY[2].
  const uint16_t buttons = (uint16_t)data[1] | ((uint16_t)data[2] << 8);

  out->B = (buttons >> 0) & 1;  // GameSir B, physical east
  out->A = (buttons >> 1) & 1;  // GameSir A, physical south
  out->Y = (buttons >> 2) & 1;  // GameSir Y, physical north
  out->X = (buttons >> 3) & 1;  // GameSir X, physical west
  out->L1 = (buttons >> 4) & 1;
  out->R1 = (buttons >> 5) & 1;
  out->L2 = (buttons >> 6) & 1;
  out->R2 = (buttons >> 7) & 1;
  out->SELECT = (buttons >> 8) & 1;
  out->START = (buttons >> 9) & 1;
  out->L3 = (buttons >> 10) & 1;
  out->R3 = (buttons >> 11) & 1;
  out->HOME = (buttons >> 12) & 1;
  out->CAPTURE = (buttons >> 13) & 1;

  parse_hat_to_dpad(data[3] & 0x0F, out);

  out->LX.value = axis16_centered(&data[4]);
  out->LX.precision = 16;
  out->LY.value = -axis16_centered(&data[6]);
  out->LY.precision = 16;
  out->RX.value = axis16_centered(&data[8]);
  out->RX.precision = 16;
  out->RY.value = -axis16_centered(&data[10]);
  out->RY.precision = 16;

  out->CONFIG.DEVICE_TYPE = DEVICE_TYPE_SWITCH;
  out->CONFIG.HAS_BTN_HOME = 1;
}

static void parse_wiimote_core_report(const uint8_t* data, uint16_t len, usb_input_report_t* out) {
  if (data == nullptr || len < 3) return;
  if (data[0] != 0x30 && data[0] != 0x31 && data[0] != 0x32 &&
      data[0] != 0x33 && data[0] != 0x34 && data[0] != 0x35 &&
      data[0] != 0x36 && data[0] != 0x37) {
    return;
  }

  const uint8_t buttons0 = data[1];
  const uint8_t buttons1 = data[2];

  out->PAD_L = (buttons0 >> 0) & 1;
  out->PAD_R = (buttons0 >> 1) & 1;
  out->PAD_D = (buttons0 >> 2) & 1;
  out->PAD_U = (buttons0 >> 3) & 1;
  out->START = (buttons0 >> 4) & 1;   // Plus
  out->A = (buttons1 >> 0) & 1;       // Two, useful as the primary sideways face button.
  out->B = (buttons1 >> 1) & 1;       // One
  out->Y = (buttons1 >> 2) & 1;       // B trigger
  out->X = (buttons1 >> 3) & 1;       // A face button
  out->SELECT = (buttons1 >> 4) & 1;  // Minus
  out->HOME = (buttons1 >> 7) & 1;

  out->CONFIG.DEVICE_TYPE = DEVICE_TYPE_DIGITAL;
  out->CONFIG.HAS_BTN_HOME = 1;
}

//=============================================================================
// Generic HID Gamepad Parser
//=============================================================================
static void parse_legacy_generic_hid_report(const uint8_t* report, uint16_t len, usb_input_report_t* out, bool has_report_id) {
  int offset = has_report_id ? 1 : 0;
  if ((int)len <= offset) return;

  const uint8_t* data = report + offset;
  int data_len = len - offset;

  if (data_len >= 8) {
    // Common layout: buttons(2) + hat(1) + LX + LY + RX + RY + triggers
    uint16_t buttons = data[0] | (data[1] << 8);

    out->A = (buttons >> 0) & 1;
    out->B = (buttons >> 1) & 1;
    out->X = (buttons >> 2) & 1;
    out->Y = (buttons >> 3) & 1;
    out->L1 = (buttons >> 4) & 1;
    out->R1 = (buttons >> 5) & 1;
    out->L2 = (buttons >> 6) & 1;
    out->R2 = (buttons >> 7) & 1;
    out->SELECT = (buttons >> 8) & 1;
    out->START = (buttons >> 9) & 1;
    out->L3 = (buttons >> 10) & 1;
    out->R3 = (buttons >> 11) & 1;
    out->HOME = (buttons >> 12) & 1;
    out->CAPTURE = (buttons >> 13) & 1;

    if (data_len >= 3) {
      uint8_t hat = data[2] & 0x0F;
      parse_hat_to_dpad(hat, out);
    }

    if (data_len >= 7) {
      out->LX.value = (int32_t)data[3] - 128;
      out->LX.precision = 8;
      out->LY.value = (int32_t)data[4] - 128;
      out->LY.precision = 8;
      out->RX.value = (int32_t)data[5] - 128;
      out->RX.precision = 8;
      out->RY.value = (int32_t)data[6] - 128;
      out->RY.precision = 8;
    }

    if (data_len >= 9) {
      out->CONFIG.HAS_ANALOG_TRIGGERS = 1;
      out->ANALOG_L2.value = data[7];
      out->ANALOG_L2.precision = 8;
      out->ANALOG_R2.value = data[8];
      out->ANALOG_R2.precision = 8;
    }
  }

  out->CONFIG.DEVICE_TYPE = DEVICE_TYPE_DUALSTICK;
}

static bool is_8bitdo_bluetooth_device(const BluetoothUsbHidDeviceData* data) {
  return data && data->device_name && strstr(data->device_name, "8BitDo") != nullptr;
}

static int32_t normalize_8bitdo_ble_axis(uint8_t value) {
  if (value == 0x7F || value == 0x80) {
    return 0;
  }
  return value > 0x7F ? (int32_t)value - 128 : (int32_t)value - 127;
}

static void parse_8bitdo_ble_report(const uint8_t* data, uint16_t len, usb_input_report_t* out) {
  if (data == nullptr || len < 9) {
    return;
  }

  // 8BitDo Ultimate 2C BLE/HOGP reports arrive as a compact DirectInput-style
  // value without the classic HIDP 0xA1 wrapper or a report ID.
  const uint8_t hat = data[0] & 0x0F;
  if (hat <= 7) {
    parse_hat_to_dpad(hat, out);
  }

  out->LX.value = normalize_8bitdo_ble_axis(data[1]);
  out->LX.precision = 8;
  out->LY.value = normalize_8bitdo_ble_axis(data[2]);
  out->LY.precision = 8;
  out->RX.value = normalize_8bitdo_ble_axis(data[3]);
  out->RX.precision = 8;
  out->RY.value = normalize_8bitdo_ble_axis(data[4]);
  out->RY.precision = 8;

  const uint16_t buttons = (uint16_t)data[7] | ((uint16_t)data[8] << 8);
  out->A = (buttons >> 0) & 1;
  out->B = (buttons >> 1) & 1;
  out->X = (buttons >> 3) & 1;
  out->Y = (buttons >> 4) & 1;
  out->L1 = (buttons >> 6) & 1;
  out->R1 = (buttons >> 7) & 1;
  out->SELECT = (buttons >> 10) & 1;
  out->START = (buttons >> 11) & 1;
  out->L3 = (buttons >> 13) & 1;
  out->R3 = (buttons >> 14) & 1;
  // Utility buttons vary by 8BitDo firmware. Keep the high-byte aliases seen
  // on some modes, and map the skipped low-byte utility bits used by BLE mode.
  out->HOME = ((buttons >> 5) | (buttons >> 12)) & 1;
  out->CAPTURE = ((buttons >> 2) | (buttons >> 15)) & 1;

  out->CONFIG.HAS_ANALOG_TRIGGERS = 1;
  out->ANALOG_L2.value = data[6];
  out->ANALOG_L2.precision = 8;
  out->ANALOG_R2.value = data[5];
  out->ANALOG_R2.precision = 8;
  out->L2 = out->L2 || data[6] > 32;
  out->R2 = out->R2 || data[5] > 32;

  out->CONFIG.DEVICE_TYPE = DEVICE_TYPE_8BITDO;
  out->CONFIG.HAS_BTN_HOME = 1;
}

//=============================================================================
// TinyUSB Callbacks
//=============================================================================

static bool normalize_generic_hid_trigger_profile(
    const hid_device_info_t& hid, HidMappingProfile& profile) {
  if (hidMappingLayoutTriggerType(profile.layout) !=
      HID_MAPPING_LAYOUT_TRIGGER_ANALOG) {
    return true;
  }
  if (profile.axis_source[4] != HID_MAPPING_SOURCE_NONE &&
      profile.axis_source[5] != HID_MAPPING_SOURCE_NONE) {
    return true;
  }

  // A generic DInput personality can expose L2/R2 as buttons even when the
  // physical controller has analog triggers. If the wizard classified that
  // personality as analog but no trigger-axis pair exists, restore the SDL
  // database's digital trigger sources instead of saving a dead L2/R2 pair.
  HidMappingProfile databaseProfile{};
  bool hasDigitalTriggerSources =
      hidBuildSdlGameControllerDbMappingProfile(
          hid.descriptor_layout, hid.mapping_key, databaseProfile) &&
      hidMappingLayoutTriggerType(databaseProfile.layout) ==
          HID_MAPPING_LAYOUT_TRIGGER_DIGITAL &&
      databaseProfile.button_source[6] != HID_MAPPING_SOURCE_NONE &&
      databaseProfile.button_source[7] != HID_MAPPING_SOURCE_NONE;

  // KingKong 2 Pro's DInput personality uses a collision-prone generic
  // 0079:0122 identity. Its exact descriptor has four stick axes and twelve
  // buttons; SDL assigns buttons 6/7 to LT/RT. Linux-order reconstruction can
  // reject this legacy descriptor before reaching those selectors, so retain
  // the exact descriptor CRC as the final authority for this one personality.
  if (!hasDigitalTriggerSources &&
      hid.mapping_key.descriptor_crc32 == 0x410ADC2Fu &&
      hid.mapping_key.vid == 0x0079 && hid.mapping_key.pid == 0x0122 &&
      hid.mapping_key.bcd_device == 0x0109 &&
      hid.descriptor_layout.button_count >= 8) {
    databaseProfile.button_source[6] = 6;
    databaseProfile.button_source[7] = 7;
    hasDigitalTriggerSources = true;
  }
  if (!hasDigitalTriggerSources) {
    return false;
  }
  profile.button_source[6] = databaseProfile.button_source[6];
  profile.button_source[7] = databaseProfile.button_source[7];
  for (uint8_t destination = 4; destination < HID_MAPPING_AXIS_COUNT;
       ++destination) {
    profile.axis_source[destination] = HID_MAPPING_SOURCE_NONE;
    profile.axis_flags[destination] = 0;
    profile.axis_center[destination] = 0;
  }
  profile.layout = static_cast<uint8_t>(
      (profile.layout & ~HID_MAPPING_LAYOUT_TRIGGER_MASK) |
      HID_MAPPING_LAYOUT_TRIGGER_DIGITAL);
  return true;
}

static void select_generic_hid_mapping(uint8_t slot) {
  hid_device_info_t& hid = hid_devices[slot];
  if (is_hori_octa_pro(hid.vid, hid.pid) &&
      hidBuildGenericHidExactMapProfile(hid.mapping_key,
                                        hid.mapping_profile)) {
    // Known OCTA personalities always use their deterministic built-in map,
    // superseding any stale profile learned before native support existed.
    hid.has_mapping_profile = false;
    hid.needs_mapping = false;
    hid.database_mapping_candidate = false;
    return;
  }
  hid.has_mapping_profile =
      hidMappingProfileFind(hid.mapping_key, hid.mapping_profile);
  if (hid.has_mapping_profile) {
    const HidMappingProfile original = hid.mapping_profile;
    if (normalize_generic_hid_trigger_profile(hid, hid.mapping_profile) &&
        memcmp(&original, &hid.mapping_profile, sizeof(original)) != 0) {
      (void)hidMappingProfileUpsert(hid.mapping_profile);
    }
  }
  hid.needs_mapping = false;
  hid.database_mapping_candidate = false;
  const bool savedProfileClassified =
      hid.has_mapping_profile &&
      (hid.mapping_profile.flags & HID_MAPPING_PROFILE_LAYOUT_CLASSIFIED) != 0
#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION)
      && (hid.mapping_profile.flags & HID_MAPPING_PROFILE_DIRECTIONS_TAUGHT) != 0
#endif
      ;
  if (!savedProfileClassified) {
    if (hidBuildGenericHidExactMapProfile(hid.mapping_key,
                                          hid.mapping_profile)) {
      // Exact built-ins supersede unclassified legacy profiles.
      hid.has_mapping_profile = false;
#if defined(ADAPT_FEATURE_DAPTOR_D9)
    } else if (hidBuildDaptorD9Profile(hid.descriptor_layout, hid.mapping_key,
                                       hid.mapping_profile)) {
      hid.has_mapping_profile = false;
#endif
    } else {
      hid.needs_mapping = true;
      if (!hid.has_mapping_profile) {
        hid.database_mapping_candidate =
            hidBuildSdlGameControllerDbMappingProfile(
                hid.descriptor_layout, hid.mapping_key,
                hid.mapping_profile);
        if (!hid.database_mapping_candidate) {
          if (hidBuildSignatureFamilyProfile(
                  static_cast<HidSignatureFamily>(hid.signature_family),
                  hid.descriptor_layout, hid.mapping_key,
                  hid.mapping_profile)) {
            // A PS3- or DS4-style licensed descriptor fixes the layout, so it
            // plays at once like an exact built-in and is never saved.
            hid.needs_mapping = false;
          } else if ((hidDescriptorLooksLikeWheel(
                          hid.descriptor_layout, hid.mapping_key.report_id) ||
                      usbIsKnownWheelVidPid(hid.vid, hid.pid)) &&
                     hidBuildWheelMappingProfile(
                         hid.descriptor_layout, hid.mapping_key,
                         usbWheelPedalsDefaultInverted(hid.vid, hid.pid),
                         nullptr, hid.mapping_profile)) {
            // Semantic Simulation-page and known DInput wheels play
            // immediately while remaining eligible for manual Remap DInput.
            hid.needs_mapping = false;
          } else {
            hidBuildDefaultMappingProfile(hid.descriptor_layout,
                                          hid.mapping_key,
                                          hid.mapping_profile);
          }
        }
      }
    }
  }
#if !defined(ADAPT_FEATURE_DINPUT_MAPPING_WIZARD)
  hid.needs_mapping = false;
  hid.database_mapping_candidate = false;
#endif
}

#if defined(ADAPT_FEATURE_DAPTOR_D9)
// A 2600-daptor D9 names its attached controller in every report, not in its
// descriptor, so the map is chosen here instead of at mount. Returns false
// until a report names one.
static bool follow_daptor_d9_controller(uint8_t slot, const uint8_t* report,
                                        uint16_t len) {
  HidMappingProfileKey& key = hid_devices[slot].mapping_key;
  const uint16_t identity = hidDaptorD9Identity(report, len,
                                                key.identity_crc16);
  if (identity != key.identity_crc16) {
    key.identity_crc16 = identity;
    select_generic_hid_mapping(slot);
  }
  return identity != 0;
}
#endif

// DS3 feature report F4 starts its input reports (core1).
static void send_ds3_enable(uint8_t slot) {
  static const uint8_t ps3_enable[] = {0x42, 0x0C, 0x00, 0x00};
  const hid_device_info_t& hid = hid_devices[slot];
  const bool submitted = tuh_hid_set_report(
      hid.dev_addr, hid.instance, 0xF4, HID_REPORT_TYPE_FEATURE,
      (void*)ps3_enable, sizeof(ps3_enable));
  if (submitted) {
    usb_host_input_retry::pacedRetryNote(
        ds3_enable_retry[slot], millis(),
        usb_host_input_retry::kDs3EnableRetryMs);
  } else {
    usb_host_input_retry::pacedRetryDefer(
        ds3_enable_retry[slot], millis(),
        usb_host_input_retry::kDs3EnableBusyRetryMs);
  }
}

// Read the Bluetooth address a wired Sony controller reports, so USB + BT
// mode can tell it is one controller on both transports (core1).
static void request_sony_usb_identity(uint8_t slot) {
  const hid_device_info_t& hid = hid_devices[slot];
  switch (hid.ctrl_type) {
    case CTRL_TYPE_PS3:
      queue_get_feature_report(hid.dev_addr, hid.instance, false, 0xF2, 17);
      break;
    case CTRL_TYPE_PS4:
      queue_get_feature_report(hid.dev_addr, hid.instance, false, 0x12, 16);
      break;
    case CTRL_TYPE_PS5:
      queue_get_feature_report(hid.dev_addr, hid.instance, false, 0x09, 20);
      break;
    default:
      return;
  }
  usb_host_input_retry::pacedRetryNote(
      sony_identity_retry[slot], millis(),
      usb_host_input_retry::kSonyIdentityRetryMs);
}

static void unmount_gc_adapter(void) {
  if (!gc_adapter.mounted) return;
  uint8_t slotsToClear[kGcAdapterPorts] = {};
  for (uint8_t p = 0; p < kGcAdapterPorts; ++p) {
    slotsToClear[p] = gc_adapter.port_slot[p];
  }
  gc_adapter.reset();
  __atomic_store_n(&gc_adapter_report_rearm_pending, false, __ATOMIC_RELEASE);
  for (uint8_t p = 0; p < kGcAdapterPorts; ++p) {
    if (slotsToClear[p] < MAX_USB_DEVICES) {
      clear_usb_device_slot(slotsToClear[p]);
    }
  }
}

static bool mount_gc_adapter(uint8_t dev_addr, uint8_t idx) {
  if (gc_adapter.mounted) {
    unmount_gc_adapter();
    usb_input_debug.mount_replace_count++;
  }
  const uint32_t now = millis();
  gc_adapter.mount(dev_addr, idx, inputusb_device_bcd(dev_addr), now);
  rejected_hid_interfaces.accept(dev_addr, idx);

  // WUP-028 stays silent until the host sends 0x13 on its interrupt OUT endpoint.
  const uint8_t initCmd = kGcAdapterInitCommand;
  const bool initSent = send_hid_report(dev_addr, idx, 0, &initCmd, 1);
  gc_adapter.noteInitAttempt(initSent, now);

  if (receiverLoaderOwnsUsbBus() ||
      hub_recovery_holds(dev_addr) ||
      !request_hid_report(dev_addr, idx)) {
    __atomic_store_n(&gc_adapter_report_rearm_pending, true, __ATOMIC_RELEASE);
  }
  return true;
}

static void process_gc_adapter_report(uint8_t const* report, uint16_t len) {
  if (!gc_adapter.mounted || !inputusb_is_gc_adapter_report(report, len)) {
    return;
  }
  gc_adapter.seen_report = true;
  for (uint8_t port = 0; port < kGcAdapterPorts; ++port) {
    const GcAdapterPortType type =
        inputusb_gc_adapter_port_type(report, len, port);
    if (type == GC_ADAPTER_PORT_EMPTY) {
      const uint8_t existing = gc_adapter.port_slot[port];
      if (existing < MAX_USB_DEVICES) {
        clear_usb_device_slot(existing);
      } else {
        gc_adapter.clearPort(port);
      }
      continue;
    }

    uint8_t slot = gc_adapter.port_slot[port];
    if (slot >= MAX_USB_DEVICES) {
      const int freeSlot = slot_for_new_device(gc_adapter.dev_addr);
      if (freeSlot < 0) {
        continue;
      }
      slot = static_cast<uint8_t>(freeSlot);
      gc_adapter.port_slot[port] = slot;
      UsbDeviceReportWrite write(slot);
      memset(&usb_devices[slot], 0, sizeof(usb_devices[slot]));
      usb_devices[slot].dev_addr = gc_adapter.dev_addr;
      usb_devices[slot].instance =
          static_cast<uint8_t>(kGcAdapterVirtualInstanceBase | port);
      usb_devices[slot].vid = kGcAdapterVid;
      usb_devices[slot].pid = kGcAdapterPid;
      usb_devices[slot].bcd_device = gc_adapter.bcd_device;
      set_device_topology(slot, gc_adapter.dev_addr, port);
    }

    gc_adapter.port_type[port] = type;
    gc_adapter.rumble_powered[port] =
        inputusb_gc_adapter_rumble_powered(report, len, port);
    usb_devices[slot].display_identity =
        (type == GC_ADAPTER_PORT_WAVEBIRD)
            ? USB_DISPLAY_IDENTITY_GC_WAVEBIRD
            : USB_DISPLAY_IDENTITY_GC_WIRED;

    usb_input_report_t decoded = {};
    if (inputusb_decode_gc_adapter_port(report, len, port, &decoded)) {
      UsbLatencyDecodeScope latencyDecode(slot, USB_LATENCY_INPUT_NATIVE);
      record_input_report_timing(slot);
      publish_device_report(slot, decoded);
      mark_device_connected(slot);
    }
  }
}

static void service_gc_adapter(uint32_t now, uint32_t watchdogMs) {
  if (!gc_adapter.mounted) {
    __atomic_store_n(&gc_adapter_report_rearm_pending, false, __ATOMIC_RELEASE);
    return;
  }
  if (!tuh_mounted(gc_adapter.dev_addr)) {
    const uint8_t deadAddr = gc_adapter.dev_addr;
    unmount_gc_adapter();
    uncount_mounted_device_addr(deadAddr);
    usb_input_debug.stale_reap_count++;
    return;
  }
  if (hub_recovery_holds(gc_adapter.dev_addr)) return;

  const bool rearmPending = __atomic_load_n(
      &gc_adapter_report_rearm_pending, __ATOMIC_ACQUIRE);
  const bool watchdogDue =
      gc_adapter.last_polled_at_ms == 0 ||
      (now - gc_adapter.last_polled_at_ms) >= watchdogMs;
  if (rearmPending || watchdogDue) {
    const bool accepted =
        request_hid_report(gc_adapter.dev_addr, gc_adapter.instance);
    gc_adapter.last_polled_at_ms = now;
    if (rearmPending && accepted) {
      __atomic_store_n(&gc_adapter_report_rearm_pending, false,
                       __ATOMIC_RELEASE);
    }
  }

  if (gc_adapter.initDue(now)) {
    const uint8_t initCmd = kGcAdapterInitCommand;
    const bool sent = send_hid_report(gc_adapter.dev_addr, gc_adapter.instance,
                                      0, &initCmd, 1);
    gc_adapter.noteInitAttempt(sent, now);
  }

  if (gc_adapter.rumbleDirty()) {
    uint8_t buf[kGcAdapterRumbleReportLength] = {};
    uint8_t mask = 0;
    const uint8_t len =
        gc_adapter.buildPendingRumbleReport(buf, sizeof(buf), &mask);
    if (len != 0 &&
        send_hid_report(gc_adapter.dev_addr, gc_adapter.instance, 0, buf, len)) {
      gc_adapter.noteRumbleSent(mask);
    }
  }
}

static bool register_hid_device(uint8_t dev_addr, uint8_t idx, uint8_t const* report_desc, uint16_t desc_len) {
  // The mounted-device scan has no descriptor; honour what the mount callback
  // decided from it (usb_host_input_retry.h).
  if (rejected_hid_interfaces.rejected(dev_addr, idx)) {
    return false;
  }
#ifdef ENABLE_USB_AUTH_SIDECAR
  // The mount callback filters the sidecar's provider; the scan must too.
  if (ps_auth_dongle_is_auth_instance(dev_addr, idx)) {
    return false;
  }
#endif
  // Composite wireless receivers commonly expose a boot-keyboard interface
  // beside the actual gamepad interface. Registering both creates a phantom
  // neutral controller and shifts the real pad to P2. Mouse interfaces are
  // likewise not controller inputs for MODERN2USB, except devices such as
  // Konami's Pop'n Music Lively controller (1CCF:1038) that declare
  // bInterfaceProtocol=Mouse while their HID report descriptor is a Joystick
  // (0x04) or Gamepad (0x05).
  const uint8_t interfaceProtocol = tuh_hid_interface_protocol(dev_addr, idx);
  uint16_t vid = 0;
  uint16_t pid = 0;
  tuh_vid_pid_get(dev_addr, &vid, &pid);
  const bool descriptorDeclaresController =
      report_desc != nullptr && desc_len >= 6 &&
      report_desc[0] == 0x05u && report_desc[1] == 0x01u &&
      report_desc[2] == 0x09u &&
      (report_desc[3] == 0x04u || report_desc[3] == 0x05u) &&
      report_desc[4] == 0xA1u && report_desc[5] == 0x01u;
  if (interfaceProtocol == HID_ITF_PROTOCOL_KEYBOARD ||
      (interfaceProtocol == HID_ITF_PROTOCOL_MOUSE &&
       !descriptorDeclaresController)) {
    record_last_hid_debug_event(
        USB_HID_DEBUG_REJECTED_KBD_MOUSE, dev_addr, idx, interfaceProtocol,
        vid, pid, CTRL_TYPE_UNKNOWN, report_desc, desc_len);
    rejected_hid_interfaces.reject(dev_addr, idx);
    return false;
  }

  usb_input_debug.last_hid_protocol = interfaceProtocol;
  usb_input_debug.last_hid_desc_len = desc_len;
  memset(usb_input_debug.last_hid_desc_head, 0,
         sizeof(usb_input_debug.last_hid_desc_head));
  if (report_desc != nullptr && desc_len > 0) {
    const uint16_t descriptorCopyLength =
        min(desc_len, (uint16_t)sizeof(usb_input_debug.last_hid_desc_head));
    memcpy(usb_input_debug.last_hid_desc_head, report_desc,
           descriptorCopyLength);
  }

  // The 8BitDo Ultimate 2C receiver exposes a vendor maintenance HID
  // collection (usage page 0xFF7A) next to its real Xbox 360/XUSB interface.
  // It is not a controller report source and must not consume a player slot.
  const bool is8BitDoVendorSideInterface =
      vid == VID_8BITDO && pid == 0x310A && report_desc != nullptr &&
      desc_len >= 3 && report_desc[0] == 0x06 &&
      report_desc[1] == 0x7A && report_desc[2] == 0xFF;
  if (is8BitDoVendorSideInterface) {
    record_last_hid_debug_event(
        USB_HID_DEBUG_REJECTED_VENDOR, dev_addr, idx, interfaceProtocol,
        vid, pid, CTRL_TYPE_UNKNOWN, report_desc, desc_len);
    rejected_hid_interfaces.reject(dev_addr, idx);
    return false;
  }

#ifdef ENABLE_USB_AUTH_SIDECAR
  // The PS5 signing dongle is an authentication provider, never a controller
  // input. Keep it out of player allocation in every output mode, including
  // the ones that do not activate the auth sidecar.
  if (ps_auth_dongle_is_ps5_provider_device(vid, pid)) {
    record_last_hid_debug_event(
        USB_HID_DEBUG_REJECTED_AUTH, dev_addr, idx, interfaceProtocol,
        vid, pid, CTRL_TYPE_UNKNOWN, report_desc, desc_len);
    rejected_hid_interfaces.reject(dev_addr, idx);
    return false;
  }
#endif

  if (inputusb_is_gc_adapter(vid, pid)) {
    record_last_hid_debug_event(
        USB_HID_DEBUG_GC_ADAPTER, dev_addr, idx, interfaceProtocol,
        vid, pid, CTRL_TYPE_UNKNOWN, report_desc, desc_len);
    return mount_gc_adapter(dev_addr, idx);
  }

  if (device_has_xbox_interface(dev_addr)) {
    record_last_hid_debug_event(
        USB_HID_DEBUG_REJECTED_VENDOR, dev_addr, idx, interfaceProtocol,
        vid, pid, CTRL_TYPE_UNKNOWN, report_desc, desc_len);
    rejected_hid_interfaces.reject(dev_addr, idx);
    return false;
  }

  int slot = find_device_by_addr(dev_addr, idx);
  if (slot >= 0) {
    // A new mount callback is a new device lifetime even when TinyUSB reuses
    // the same address/interface. Replace any record left by a missed unmount
    // so the new controller cannot inherit the previous type and report.
    clear_usb_device_slot(static_cast<uint8_t>(slot));
    usb_input_debug.mount_replace_count++;
  } else {
    // Two dongles must not keep evicting each other's idle interfaces.
    const bool steam_dongle = vid == kSteamControllerVid && pid == kSteamControllerDonglePid;
    slot = slot_for_new_device(dev_addr, !steam_dongle);
    // The scan retries these idle interfaces every pass. Keep the last mount
    // diagnostic intact while another device is using the slot.
    if (slot < 0 && steam_dongle && report_desc == nullptr) return false;
  }
  if (slot < 0) {
    record_last_hid_debug_event(
        USB_HID_DEBUG_REJECTED_NO_SLOT, dev_addr, idx, interfaceProtocol,
        vid, pid, CTRL_TYPE_UNKNOWN, report_desc, desc_len);
    return false;
  }

  controller_type_t ctrl_type = identify_controller(vid, pid);
  if (ctrl_type == CTRL_TYPE_GENERIC_HID &&
      inputusb_is_sonik_dinput_device(vid, pid)) {
    ctrl_type = CTRL_TYPE_SONIK_DINPUT;
  }
  record_last_hid_debug_event(
      USB_HID_DEBUG_MOUNTED, dev_addr, idx, interfaceProtocol,
      vid, pid, static_cast<uint8_t>(ctrl_type), report_desc, desc_len);

  // A 2.4 GHz receiver can remain mounted with no controller paired. Reserve
  // its gamepad interface slot, but expose it to the neutral-frame pipeline
  // only after an actual input report arrives.
  {
    UsbDeviceReportWrite write(static_cast<uint8_t>(slot));
    usb_devices[slot].connected = false;
    usb_devices[slot].dev_addr = dev_addr;
    usb_devices[slot].instance = idx;
    usb_devices[slot].vid = vid;
    usb_devices[slot].pid = pid;
    set_device_topology(slot, dev_addr, idx);
    memset(&usb_devices[slot].report, 0, sizeof(usb_input_report_t));
    usb_devices[slot].report.CONFIG.DEVICE_TYPE = device_type_for_controller(ctrl_type);
    usb_devices[slot].report.CONFIG.HAS_BTN_HOME =
        (ctrl_type == CTRL_TYPE_PS3 ||
         ctrl_type == CTRL_TYPE_PS4 ||
         ctrl_type == CTRL_TYPE_PS5 ||
         ctrl_type == CTRL_TYPE_SWITCH_PRO ||
         ctrl_type == CTRL_TYPE_SWITCH2_PRO ||
         ctrl_type == CTRL_TYPE_SWITCH_JOYCON ||
         ctrl_type == CTRL_TYPE_STEAM_CONTROLLER ||
         ctrl_type == CTRL_TYPE_XINPUT);
  }
  steam_controller_state[slot].reset();

  hid_devices[slot].mounted = true;
  hid_devices[slot].dev_addr = dev_addr;
  hid_devices[slot].instance = idx;
  hid_devices[slot].vid = vid;
  hid_devices[slot].pid = pid;
  hid_devices[slot].ctrl_type = ctrl_type;
  hid_devices[slot].switch_usb_init_needed = is_switch_usb_init_controller(ctrl_type);
  hid_devices[slot].switch_usb_init_finished = !hid_devices[slot].switch_usb_init_needed;
  hid_devices[slot].switch_usb_init_state = hid_devices[slot].switch_usb_init_needed ? 0x01 : 0x00;
  hid_devices[slot].switch_usb_pending_command = 0;
  hid_devices[slot].switch_usb_sequence_step = 0;
  hid_devices[slot].switch_usb_packet_number = 0;
  hid_devices[slot].switch_usb_inflight_command = 0;
  hid_devices[slot].switch_usb_expected_ack_report = 0;
  hid_devices[slot].switch_usb_expected_ack_value = 0;
  hid_devices[slot].switch_usb_retry_count = 0;
  hid_devices[slot].switch_usb_restart_count = 0;
  hid_devices[slot].switch_usb_waiting_ack = false;
  hid_devices[slot].switch_usb_waiting_input = false;
  hid_devices[slot].switch_usb_retry_at_ms = 0;
  hid_devices[slot].switch_usb_ack_deadline_ms = 0;
  hid_devices[slot].switch_usb_rumble_enabled = false;
  hid_devices[slot].switch_usb_rumble_enable_pending = false;
  hid_devices[slot].switch_usb_rumble_enable_sent_ms = 0;
  hid_devices[slot].switch_usb_rumble_retry_at_ms = 0;
  hid_devices[slot].switch_stick_calib = switchProDefaultStickCalibration();
  clear_switch_slot_runtime(slot);
  usb_devices[slot].switch_init_state = 0;
  usb_devices[slot].switch_init_pending = 0;
  usb_devices[slot].switch_init_attempt_count = 0;
  usb_devices[slot].switch_init_fail_count = 0;

  tusb_desc_device_t deviceDescriptor = {};
  const bool hasDeviceDescriptor =
      tuh_descriptor_get_device_local(dev_addr, &deviceDescriptor);
  memset(&hid_devices[slot].mapping_key, 0,
         sizeof(hid_devices[slot].mapping_key));
  hid_devices[slot].mapping_key.vid = vid;
  hid_devices[slot].mapping_key.pid = pid;
  hid_devices[slot].mapping_key.bcd_device =
      hasDeviceDescriptor ? deviceDescriptor.bcdDevice : 0;
  usb_devices[slot].bcd_device = hid_devices[slot].mapping_key.bcd_device;
  classify_kk2_hid_display_identity(static_cast<uint8_t>(slot));
  hid_devices[slot].mapping_key.transport = HID_MAPPING_TRANSPORT_USB;
  hid_devices[slot].mapping_key.interface_number = idx;
  hid_devices[slot].mapping_key.descriptor_crc32 =
      hidDescriptorCrc32(report_desc, desc_len);
  hid_devices[slot].has_mapping_profile = false;
  hid_devices[slot].needs_mapping = false;
  hid_devices[slot].database_mapping_candidate = false;
  hid_devices[slot].signature_family = HID_SIGNATURE_FAMILY_NONE;
#if defined(ADAPT_FEATURE_DAPTOR_D9)
  hid_devices[slot].daptor_d9 = false;
#endif
#ifdef ENABLE_HID_COMPAT_CAPTURE
  hid_devices[slot].capture_descriptor_length =
      min(desc_len, static_cast<uint16_t>(
          sizeof(hid_devices[slot].capture_descriptor)));
  hid_devices[slot].capture_descriptor_truncated =
      desc_len > sizeof(hid_devices[slot].capture_descriptor);
  hid_devices[slot].capture_report_sequence = 0;
  memset(hid_devices[slot].capture_descriptor, 0,
         sizeof(hid_devices[slot].capture_descriptor));
  if (report_desc != nullptr &&
      hid_devices[slot].capture_descriptor_length != 0) {
    memcpy(hid_devices[slot].capture_descriptor, report_desc,
           hid_devices[slot].capture_descriptor_length);
  }
#endif

  hid_devices[slot].quirk_context = genericHidQuirkContext(
      vid, pid, hid_devices[slot].mapping_key.bcd_device, idx);
  const uint8_t* decodedReportDescriptor = report_desc;
  if (ctrl_type == CTRL_TYPE_GENERIC_HID &&
      genericHidApplyDescriptorFixup(
          hid_devices[slot].quirk_context, report_desc, desc_len,
          generic_hid_quirk_descriptor,
          sizeof(generic_hid_quirk_descriptor))) {
    decodedReportDescriptor = generic_hid_quirk_descriptor;
  }

  const bool hasDecodedLayout = ctrl_type == CTRL_TYPE_GENERIC_HID &&
      hidParseReportDescriptor(decodedReportDescriptor, desc_len,
                               hid_devices[slot].descriptor_layout);
  if (hasDecodedLayout) {
#if defined(ADAPT_FEATURE_DAPTOR_D9)
    hid_devices[slot].daptor_d9 = hidIsDaptorD9(
        vid, pid, hid_devices[slot].descriptor_layout);
#endif
    genericHidApplyLayoutQuirks(
        hid_devices[slot].quirk_context,
        hid_devices[slot].descriptor_layout);
    hid_devices[slot].mapping_key.report_id =
        hidPreferredGamepadReportId(hid_devices[slot].descriptor_layout);
    hid_devices[slot].signature_family = hidClassifyDescriptorSignature(
        decodedReportDescriptor, desc_len,
        hid_devices[slot].descriptor_layout,
        hid_devices[slot].mapping_key.report_id);
#if defined(ADAPT_FEATURE_DAPTOR_D9)
    if (hid_devices[slot].daptor_d9) {
      // Unassigned, and so neutral, until a report names the controller.
      hidMappingProfileInitialize(hid_devices[slot].mapping_profile,
                                  hid_devices[slot].mapping_key);
    } else
#endif
    {
      select_generic_hid_mapping(static_cast<uint8_t>(slot));
    }
  }


  // Check for report ID when TinyUSB gives us the descriptor. Recovery mounts
  // can happen from the core1 host scan without a descriptor, so keep that
  // path conservative and avoid underflowing desc_len.
  hid_devices[slot].has_report_id = hasDecodedLayout
      ? hid_devices[slot].descriptor_layout.has_report_ids : false;
  hid_devices[slot].report_id = hasDecodedLayout
      ? hid_devices[slot].descriptor_layout.first_report_id : 0;
  if (!hasDecodedLayout && report_desc != nullptr && desc_len >= 2) {
    for (uint16_t i = 0; i + 1 < desc_len; i++) {
      if (report_desc[i] == 0x85) {
        hid_devices[slot].has_report_id = true;
        hid_devices[slot].report_id = report_desc[i + 1];
        break;
      }
    }
  }
  if (ctrl_type == CTRL_TYPE_PS4 || ctrl_type == CTRL_TYPE_PS5) {
    // Known wired Sony devices remain report-ID 0x01 even when a recovery
    // mount occurs before TinyUSB provides their descriptor.
    hid_devices[slot].has_report_id = true;
    hid_devices[slot].report_id = 0x01;
  }

  // PS3 needs special init to start sending reports. The mounted-device scan
  // repeats it until the first input report arrives.
  if (ctrl_type == CTRL_TYPE_PS3) {
    send_ds3_enable(static_cast<uint8_t>(slot));
  }

  if (hid_devices[slot].switch_usb_init_needed) {
    queue_switch_usb_command(
        &hid_devices[slot], kSwitchUsbInitSequence[0]);
    hid_devices[slot].switch_usb_retry_at_ms = millis() + 250;
  }

  // Sony controllers expose their Bluetooth address through a USB feature
  // report. Fetch it once so USB + BT mode can recognize the same physical
  // controller on both transports. DS3 report F2 carries the address at
  // offset four in reverse byte order; usbBtIdentityMatches() accepts either
  // order. The shared queue can drop the request, so the mounted-device scan
  // asks again until the identity is valid (usb_host_input_retry.h).
  request_sony_usb_identity(static_cast<uint8_t>(slot));
  rejected_hid_interfaces.accept(dev_addr, idx);

  hid_report_last_polled_at_ms[slot] = millis();
  if (receiverLoaderOwnsUsbBus() ||
      hub_recovery_holds(dev_addr)) {
    __atomic_store_n(&generic_hid_report_rearm_pending[slot], true,
                     __ATOMIC_RELEASE);
  } else if (!request_hid_report(dev_addr, idx)) {
    __atomic_store_n(&generic_hid_report_rearm_pending[slot], true,
                     __ATOMIC_RELEASE);
  }
  return true;
}

uint8_t get_usb_device_count(void) {
  return connected_input_device_count();
}

usb_input_debug_status_t inputusb_debug_status(void) {
  usb_input_debug_status_t status = usb_input_debug;
  const int slot = find_device_by_addr(status.last_dev_addr,
                                       status.last_instance);
  if (slot >= 0 && usb_devices[slot].last_input_report_len != 0) {
    const usb_input_device_t& device = usb_devices[slot];
    memset(status.last_report_head, 0, sizeof(status.last_report_head));
    status.last_report_len = device.last_input_report_len;
    const uint8_t copyLength = min(
        device.last_input_report_len,
        static_cast<uint8_t>(sizeof(status.last_report_head)));
    memcpy(status.last_report_head, device.last_input_report, copyLength);
  } else if (slot < 0) {
    status.last_report_len = 0;
    memset(status.last_report_head, 0, sizeof(status.last_report_head));
  }
  return status;
}

void inputusb_report_rate_reset(void) {
  // Publish the new window start before its generation. A callback racing this
  // reset may finish in the old generation; snapshots ignore that old state.
  __atomic_store_n(&usb_input_report_rate_active, false, __ATOMIC_RELEASE);
  __atomic_store_n(&usb_input_report_rate_started_us, micros(),
                   __ATOMIC_RELAXED);
  __atomic_add_fetch(&usb_input_report_rate_generation, 1u,
                     __ATOMIC_RELEASE);
  __atomic_store_n(&usb_input_report_rate_active, true, __ATOMIC_RELEASE);
}

void inputusb_report_rate_stop(void) {
  __atomic_store_n(&usb_input_report_rate_active, false, __ATOMIC_RELEASE);
}

bool inputusb_report_rate_snapshot(uint8_t device_index,
                                   usb_input_report_rate_t* snapshot) {
  if (snapshot == nullptr || device_index >= MAX_USB_DEVICES) return false;
  memset(snapshot, 0, sizeof(*snapshot));

  uint32_t generation = 0;
  uint32_t started_us = 0;
  bool stable_window = false;
  for (uint8_t attempt = 0; attempt < 4; ++attempt) {
    const uint32_t before = __atomic_load_n(
        &usb_input_report_rate_generation, __ATOMIC_ACQUIRE);
    const uint32_t start = __atomic_load_n(
        &usb_input_report_rate_started_us, __ATOMIC_RELAXED);
    const uint32_t after = __atomic_load_n(
        &usb_input_report_rate_generation, __ATOMIC_ACQUIRE);
    if (before == after) {
      generation = after;
      started_us = start;
      stable_window = true;
      break;
    }
  }
  if (!stable_window) return false;

  const uint32_t now = micros();
  snapshot->reset_generation = generation;
  snapshot->window_us = now - started_us;
  usb_input_report_rate_state_t& state =
      usb_input_report_rate_states[device_index];
  for (uint8_t attempt = 0; attempt < 4; ++attempt) {
    const uint32_t before =
        __atomic_load_n(&state.sequence, __ATOMIC_ACQUIRE);
    if ((before & 1u) != 0) continue;
    const uint32_t state_generation = state.reset_generation;
    const uint32_t report_count = state.report_count;
    const uint32_t last_report_us = state.last_report_us;
    const uint32_t last_gap_us = state.last_gap_us;
    const uint32_t min_gap_us = state.min_gap_us;
    const uint32_t max_gap_us = state.max_gap_us;
    const uint32_t after =
        __atomic_load_n(&state.sequence, __ATOMIC_ACQUIRE);
    if (before != after || (after & 1u) != 0) continue;

    if (state_generation == generation) {
      snapshot->report_count = report_count;
      snapshot->last_report_age_us =
          last_report_us == 0 ? 0 : now - last_report_us;
      snapshot->last_gap_us = last_gap_us;
      snapshot->min_gap_us = min_gap_us;
      snapshot->max_gap_us = max_gap_us;
    }
    snapshot->valid = true;
    return true;
  }
  return false;
}

uint32_t inputusb_generic_mapping_pending(uint8_t slot) {
  const bool pending = slot < MAX_USB_DEVICES && usb_devices[slot].connected &&
                       hid_devices[slot].mounted &&
                       hid_devices[slot].ctrl_type == CTRL_TYPE_GENERIC_HID &&
                       hid_devices[slot].descriptor_layout.valid &&
                       hid_devices[slot].needs_mapping;
  return pending ? usb_devices[slot].connection_order : 0;
}

bool inputusb_generic_accept_current_mapping(uint8_t device_index) {
  if (device_index >= MAX_USB_DEVICES) return false;
  hid_device_info_t& hid = hid_devices[device_index];
  if (!usb_devices[device_index].connected || !hid.mounted ||
      hid.ctrl_type != CTRL_TYPE_GENERIC_HID ||
      !hid.descriptor_layout.valid) {
    return false;
  }
  hid.needs_mapping = false;
  hid.database_mapping_candidate = false;
  return true;
}

bool inputusb_generic_learning_snapshot(uint8_t device_index,
                                        usb_hid_learning_snapshot_t* snapshot) {
  if (!snapshot || device_index >= MAX_USB_DEVICES) {
    return false;
  }
  memset(snapshot, 0, sizeof(*snapshot));
  const hid_device_info_t& hid = hid_devices[device_index];
  if (!usb_devices[device_index].connected || !hid.mounted ||
      hid.ctrl_type != CTRL_TYPE_GENERIC_HID || !hid.descriptor_layout.valid) {
    return false;
  }
  snapshot->available = true;
  snapshot->needs_mapping = hid.needs_mapping;
  snapshot->database_mapping_candidate = hid.database_mapping_candidate;
  const usb_input_report_t& mapped = usb_devices[device_index].report;
  snapshot->mapped_dpad_mask =
      (mapped.PAD_U ? 0x01 : 0) | (mapped.PAD_D ? 0x02 : 0) |
      (mapped.PAD_L ? 0x04 : 0) | (mapped.PAD_R ? 0x08 : 0);
  snapshot->mapped_face_buttons =
      (mapped.A ? 0x01 : 0) | (mapped.B ? 0x02 : 0) |
      (mapped.X ? 0x04 : 0) | (mapped.Y ? 0x08 : 0);
  snapshot->mapping_layout = hid.mapping_profile.layout;
  snapshot->mapping_profile_flags = hid.mapping_profile.flags;
  snapshot->device_index = device_index;
  snapshot->vid = hid.vid;
  snapshot->pid = hid.pid;
  snapshot->buttons = hid.decoded_state.buttons;
  snapshot->button_valid_mask = hid.decoded_state.button_valid_mask;
  memcpy(snapshot->axes, hid.decoded_state.axes, sizeof(snapshot->axes));
  snapshot->axis_valid_mask = hid.decoded_state.axis_valid_mask;
  for (uint8_t axis = 0; axis < hid.descriptor_layout.axis_count; ++axis) {
    snapshot->axis_min[axis] = hid.descriptor_layout.axes[axis].logical_min;
    snapshot->axis_max[axis] = hid.descriptor_layout.axes[axis].logical_max;
    if (!(snapshot->axis_valid_mask & (1u << axis))) continue;
    const int8_t direction = hidAxisDpadDirection(
        hid.descriptor_layout.axes[axis], snapshot->axes[axis]);
    if (direction < 0) snapshot->axis_negative_mask |= 1u << axis;
    if (direction > 0) snapshot->axis_positive_mask |= 1u << axis;
  }
  snapshot->dpad_mask = hid.decoded_state.dpad_mask;
  snapshot->hat = hid.decoded_state.hat;
  snapshot->hat_present = hid.decoded_state.hat_present;
  snapshot->descriptor_button_count = hid.descriptor_layout.button_count;
  snapshot->descriptor_axis_count = hid.descriptor_layout.axis_count;
  snapshot->descriptor_has_hat = hid.descriptor_layout.has_hat;
  snapshot->descriptor_dpad_mask = hid.descriptor_layout.dpad_mask;
  snapshot->report_id = hid.decoded_state.report_id;
  return true;
}

bool inputusb_generic_save_mapping(uint8_t device_index,
                                   const uint8_t button_sources[HID_MAPPING_BUTTON_COUNT],
                                   const uint8_t dpad_button_sources[4],
                                   const uint8_t axis_sources[HID_MAPPING_AXIS_COUNT],
                                   const uint8_t axis_flags[HID_MAPPING_AXIS_COUNT],
                                   const uint16_t axis_centers[HID_MAPPING_AXIS_COUNT],
                                   uint8_t classified_layout,
                                   bool ignore_future_prompt,
                                   bool database_confirmed,
                                   const HidMappingProfile* base_profile,
                                   const HidMappingProfile* direction_profile,
                                   bool* missing_trigger_axes) {
  if (missing_trigger_axes) *missing_trigger_axes = false;
  if (direction_profile &&
      !(direction_profile->flags & HID_MAPPING_PROFILE_DIRECTIONS_TAUGHT)) {
    return false;
  }
  if (device_index >= MAX_USB_DEVICES || !button_sources ||
      !dpad_button_sources || !axis_sources ||
      !axis_flags || !axis_centers ||
      hidMappingControllerStyle(classified_layout) ==
          HID_MAPPING_LAYOUT_UNSPECIFIED ||
      !hidMappingControllerStyleValid(classified_layout) ||
      hidMappingLayoutTriggerType(classified_layout) ==
          HID_MAPPING_LAYOUT_TRIGGER_MASK) {
    return false;
  }
  hid_device_info_t& hid = hid_devices[device_index];
  if (!hid.mounted || hid.ctrl_type != CTRL_TYPE_GENERIC_HID ||
      !hid.descriptor_layout.valid) {
    return false;
  }

  HidMappingProfile profile{};
  const bool useBase =
      base_profile != nullptr &&
      memcmp(&base_profile->key, &hid.mapping_key,
             sizeof(hid.mapping_key)) == 0;
  if (useBase) {
    profile = *base_profile;
  } else {
    hidMappingProfileInitialize(profile, hid.mapping_key);
  }

  memcpy(profile.button_source, button_sources, sizeof(profile.button_source));
  memcpy(profile.axis_source, axis_sources, sizeof(profile.axis_source));
  memcpy(profile.axis_center, axis_centers, sizeof(profile.axis_center));
  for (uint8_t axis = 0; axis < HID_MAPPING_AXIS_COUNT; ++axis) {
    const uint8_t packedDpad =
        useBase && axis < 4 ? (profile.axis_flags[axis] & 0xFC) : 0;
    profile.axis_flags[axis] =
        static_cast<uint8_t>(packedDpad | (axis_flags[axis] & 0x03));
  }

  bool hasButtonDpad = false;
  for (uint8_t direction = 0; direction < 4; ++direction) {
    hasButtonDpad =
        hasButtonDpad ||
        dpad_button_sources[direction] != HID_MAPPING_SOURCE_NONE;
  }
  if (hasButtonDpad) {
    profile.flags &= ~(HID_MAPPING_PROFILE_BUTTON_DPAD |
                       HID_MAPPING_PROFILE_AXIS_DPAD);
    for (uint8_t direction = 0; direction < 4; ++direction) {
      profile.axis_flags[direction] &= 0x03;
      hidMappingProfileSetButtonDpadSource(
          profile, direction, dpad_button_sources[direction]);
    }
  }

  profile.layout = classified_layout;
  if (!normalize_generic_hid_trigger_profile(hid, profile)) {
    if (missing_trigger_axes) *missing_trigger_axes = true;
    return false;
  }
  if (!useBase) {
    // Learned directions replace the hat rather than competing with it.
    profile.hat_source = hid.descriptor_layout.has_hat && !hasButtonDpad
        ? 0 : HID_MAPPING_SOURCE_NONE;
  }
  profile.flags &= ~HID_MAPPING_PROFILE_DIRECTIONS_TAUGHT;
  if (direction_profile) {
    constexpr uint8_t directionFlags = HID_MAPPING_PROFILE_BUTTON_DPAD |
        HID_MAPPING_PROFILE_AXIS_DPAD | HID_MAPPING_PROFILE_DIRECTIONS_TAUGHT;
    profile.flags = (profile.flags & ~directionFlags) |
                    (direction_profile->flags & directionFlags);
    profile.hat_source = direction_profile->hat_source;
    for (uint8_t direction = 0; direction < 4; ++direction) {
      profile.axis_flags[direction] = (profile.axis_flags[direction] & 0x03) |
          (direction_profile->axis_flags[direction] & 0xfc);
    }
  }
  profile.flags &= ~(HID_MAPPING_PROFILE_IGNORED |
                     HID_MAPPING_PROFILE_DATABASE_CONFIRMED);
  profile.flags |= HID_MAPPING_PROFILE_VALID |
                   HID_MAPPING_PROFILE_LEARNED |
                   HID_MAPPING_PROFILE_LAYOUT_CLASSIFIED;
  if (ignore_future_prompt) {
    profile.flags |= HID_MAPPING_PROFILE_IGNORED;
  }
  if (database_confirmed) {
    profile.flags |= HID_MAPPING_PROFILE_DATABASE_CONFIRMED;
  }
  if (!hidMappingProfileUpsert(profile)) {
    return false;
  }
  hid.mapping_profile = profile;
  hid.has_mapping_profile = true;
  hid.needs_mapping = false;
  hid.database_mapping_candidate = false;
  publish_mapping_revision(device_index);
  recover_generic_hid_after_mapping_change(device_index);

#if defined(ADAPT_CAP_MAPPING_EXPORT_STORE)
  // Cache the gamecontrollerdb line now, while this controller's descriptor is
  // still in hand. USB2DB15 has one port, so it is gone before a PC sees us.
  {
    char line[MAPPING_EXPORT_LINE_SIZE];
    if (sdlGameControllerDbFormatMapping(
            hid.descriptor_layout, profile.key, profile,
            sdlGameControllerDbName(profile.key.vid, profile.key.pid,
                                    profile.key.bcd_device),
            line, sizeof(line)) > 0) {
      HidMappingProfile persisted{};
      if (hidMappingProfileFind(profile.key, persisted)) {
        mappingExportStoreSave(persisted, line);  // Reports its own verified save status.
      } else {
        mappingExportSetStatus(MappingExportStatus::WriteFailed);
      }
    } else {
      mappingExportSetStatus(MappingExportStatus::Unavailable);
    }
  }
#endif
  return true;
}
bool inputusb_generic_save_automatic_mapping(uint8_t device_index) {
  if (device_index >= MAX_USB_DEVICES) {
    return false;
  }
  hid_device_info_t& hid = hid_devices[device_index];
  if (!usb_devices[device_index].connected || !hid.mounted ||
      hid.ctrl_type != CTRL_TYPE_GENERIC_HID ||
      !hid.descriptor_layout.valid) {
    return false;
  }

  HidMappingProfile profile{};
  if (!hidBuildAutomaticMappingProfile(
          hid.descriptor_layout, hid.decoded_state, hid.mapping_key, profile)) {
    return false;
  }
  profile.flags |= HID_MAPPING_PROFILE_IGNORED;
  if (!hidMappingProfileUpsert(profile)) {
    return false;
  }
  hid.mapping_profile = profile;
  hid.has_mapping_profile = true;
  hid.needs_mapping = false;
  hid.database_mapping_candidate = false;
  publish_mapping_revision(device_index);
  recover_generic_hid_after_mapping_change(device_index);
  return true;
}

bool inputusb_generic_can_map(uint8_t device_index) {
  if (device_index >= MAX_USB_DEVICES) return false;
  const hid_device_info_t& hid = hid_devices[device_index];
  return usb_devices[device_index].connected && hid.mounted &&
         hid.ctrl_type == CTRL_TYPE_GENERIC_HID &&
         hid.descriptor_layout.valid;
}

bool inputusb_generic_has_saved_mapping(uint8_t device_index) {
  if (!inputusb_generic_can_map(device_index)) return false;
  const hid_device_info_t& hid = hid_devices[device_index];
  return hid.has_mapping_profile;
}

// The report descriptor a mapping was built against. Needed to print that
// mapping in SDL's Linux button order, which only the descriptor defines.
bool inputusb_generic_copy_descriptor_layout(uint8_t device_index,
                                             HidDescriptorLayout* layout) {
  if (layout == nullptr || device_index >= MAX_USB_DEVICES) return false;
  const hid_device_info_t& hid = hid_devices[device_index];
  if (!hid.mounted || !hid.descriptor_layout.valid) return false;
  *layout = hid.descriptor_layout;
  return true;
}

bool inputusb_generic_copy_active_mapping(uint8_t device_index,
                                          HidMappingProfile* profile) {
  if (profile == nullptr || !inputusb_generic_can_map(device_index)) {
    return false;
  }
  *profile = hid_devices[device_index].mapping_profile;
  return true;
}

uint8_t inputusb_generic_mapping_layout(uint8_t device_index,
                                        bool* classified) {
  if (classified != nullptr) {
    *classified = false;
  }
  if (!inputusb_generic_can_map(device_index)) {
    return HID_MAPPING_LAYOUT_UNSPECIFIED;
  }
  const HidMappingProfile& profile =
      hid_devices[device_index].mapping_profile;
  if (classified != nullptr) {
    *classified =
        (profile.flags & HID_MAPPING_PROFILE_LAYOUT_CLASSIFIED) != 0;
  }
  return profile.layout;
}

bool inputusb_generic_capture_mapping(
    uint8_t device_index, usb_hid_mapping_target_t* target) {
  if (target == nullptr || !inputusb_generic_can_map(device_index)) {
    return false;
  }
  target->device_index = device_index;
  target->connection_order = usb_devices[device_index].connection_order;
  target->key = hid_devices[device_index].mapping_key;
  return target->connection_order != 0;
}

bool inputusb_generic_capture_saved_mapping(
    uint8_t device_index, usb_hid_mapping_target_t* target) {
  return inputusb_generic_has_saved_mapping(device_index) &&
         inputusb_generic_capture_mapping(device_index, target);
}

bool inputusb_generic_confirm_database_mapping(uint8_t device_index) {
  if (!inputusb_generic_can_map(device_index)) return false;
  hid_device_info_t& hid = hid_devices[device_index];
  if (!hid.database_mapping_candidate || !hid.needs_mapping) return false;

  HidMappingProfile profile = hid.mapping_profile;
  profile.flags |= HID_MAPPING_PROFILE_DATABASE_CONFIRMED;
  if (!hidMappingProfileUpsert(profile)) return false;

  hid.mapping_profile = profile;
  hid.has_mapping_profile = true;
  hid.needs_mapping = false;
  hid.database_mapping_candidate = false;
  publish_mapping_revision(device_index);
  recover_generic_hid_after_mapping_change(device_index);
  return true;
}

bool inputusb_generic_prepare_remap(
    const usb_hid_mapping_target_t* target) {
  if (target == nullptr || target->device_index >= MAX_USB_DEVICES) {
    return false;
  }
  const uint8_t deviceIndex = target->device_index;
  if (!inputusb_generic_can_map(deviceIndex) ||
      target->connection_order == 0 ||
      usb_devices[deviceIndex].connection_order != target->connection_order ||
      memcmp(&hid_devices[deviceIndex].mapping_key, &target->key,
             sizeof(target->key)) != 0) {
    return false;
  }

  // Do not erase the durable profile before an interactive wizard. The live
  // profile is the wizard's seed and remains the rollback state if the user
  // cancels. A successful Save atomically replaces it.
  hid_device_info_t& hid = hid_devices[deviceIndex];
  hid.needs_mapping = true;
  hid.database_mapping_candidate = false;
  return true;
}

bool inputusb_generic_reset_mapping(
    const usb_hid_mapping_target_t* target) {
  if (target == nullptr || target->device_index >= MAX_USB_DEVICES) {
    return false;
  }
  const uint8_t deviceIndex = target->device_index;
  if (!inputusb_generic_can_map(deviceIndex) ||
      target->connection_order == 0 ||
      usb_devices[deviceIndex].connection_order != target->connection_order ||
      memcmp(&hid_devices[deviceIndex].mapping_key, &target->key,
             sizeof(target->key)) != 0) {
    return false;
  }

  const bool hadSavedMapping = inputusb_generic_has_saved_mapping(deviceIndex);
  if (hadSavedMapping && !hidMappingProfileRemove(target->key)) {
    return false;
  }

  // Flash programming can pause the USB-host core. Revalidate the exact
  // attachment before replacing either a learned or database-derived map.
  usb_hid_mapping_target_t current{};
  if (!inputusb_generic_capture_mapping(deviceIndex, &current) ||
      current.connection_order != target->connection_order ||
      memcmp(&current.key, &target->key, sizeof(target->key)) != 0) {
    return false;
  }

  hid_device_info_t& hid = hid_devices[deviceIndex];
  hid.has_mapping_profile = false;
  hidBuildDefaultMappingProfile(hid.descriptor_layout, hid.mapping_key,
                                hid.mapping_profile);
  hid.needs_mapping = true;
  hid.database_mapping_candidate = false;
  publish_mapping_revision(deviceIndex);
  // A reset is commonly followed immediately by the full mapping wizard; do
  // not tear down its captured device identity before the wizard starts.
  __atomic_store_n(&generic_hid_report_rearm_pending[deviceIndex], true,
                   __ATOMIC_RELEASE);
  return true;
}

#ifdef ENABLE_HID_COMPAT_CAPTURE
#include "input_usb_capture_impl.inc"
#endif

void inputusb_device_mount_cb(uint8_t daddr) {
  count_mounted_device_addr(daddr);
  usb_input_debug.device_mount_count++;
  usb_input_debug.last_dev_addr = daddr;
  (void)daddr;
}

void inputusb_write_device_debug(Print& out) {
  char line[168];
  for (uint8_t daddr = 1; daddr <= CFG_TUH_DEVICE_MAX; ++daddr) {
    if (!tuh_mounted(daddr)) continue;
    tuh_bus_info_t busInfo = {};
    tuh_bus_info_get(daddr, &busInfo);
    tusb_desc_device_t desc = {};
    const bool hasDesc = tuh_descriptor_get_device_local(daddr, &desc);
    uint16_t vid = 0;
    uint16_t pid = 0;
    tuh_vid_pid_get(daddr, &vid, &pid);
    snprintf(line, sizeof(line),
             "USBDEV ADDR=%u HUB=%u/%u VID=%04X PID=%04X BCD=%04X CLASS=%02X/%02X/%02X EP0=%u CFG=%u HID=%u PWR=%u",
             daddr, busInfo.hub_addr, busInfo.hub_port, vid, pid,
             hasDesc ? desc.bcdDevice : 0u,
             hasDesc ? desc.bDeviceClass : 0u,
             hasDesc ? desc.bDeviceSubClass : 0u,
             hasDesc ? desc.bDeviceProtocol : 0u,
             hasDesc ? desc.bMaxPacketSize0 : 0u,
             hasDesc ? desc.bNumConfigurations : 0u,
             tuh_hid_itf_get_count(daddr),
             usb_host_callback_max_power_ma(daddr));
    out.println(line);
  }

  if (last_hid_debug_event.valid) {
    snprintf(line, sizeof(line),
             "USBHID LAST OUTCOME=%s ADDR=%u ITF=%u PROTO=%u VID=%04X PID=%04X BCD=%04X TYPE=%u DESC_LEN=%u TRUNC=%u CRC=0x%08lX",
             usb_hid_debug_outcome_name(last_hid_debug_event.outcome),
             last_hid_debug_event.dev_addr,
             last_hid_debug_event.interface_number,
             last_hid_debug_event.interface_protocol,
             last_hid_debug_event.vid, last_hid_debug_event.pid,
             last_hid_debug_event.bcd_device,
             last_hid_debug_event.ctrl_type,
             last_hid_debug_event.descriptor_len,
             last_hid_debug_event.truncated ? 1u : 0u,
             static_cast<unsigned long>(last_hid_debug_event.descriptor_crc32));
    out.println(line);
    for (uint16_t off = 0; off < last_hid_debug_event.stored_len; off += 32) {
      const uint16_t chunk = min(
          static_cast<uint16_t>(32),
          static_cast<uint16_t>(last_hid_debug_event.stored_len - off));
      snprintf(line, sizeof(line), "USBHID DESC OFFSET=%u DATA=", off);
      out.print(line);
      print_hex_bytes(out, last_hid_debug_event.descriptor_bytes + off, chunk);
      out.println();
    }
  }

  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    const usb_input_device_t& dev = usb_devices[slot];
    const hid_device_info_t& hid = hid_devices[slot];
    if (!hid.mounted && !dev.connected && dev.dev_addr == 0) continue;
    const char* name = inputusb_device_display_name(slot);
    snprintf(line, sizeof(line),
             "USBSLOT S=%u C=%u %u/%u %04X:%04X B=%04X T=%u \"%s\" R=%lu M=%u/%u/%u SG=%u",
             slot, dev.connected ? 1u : 0u, dev.dev_addr, dev.instance,
             dev.vid, dev.pid, dev.bcd_device,
             static_cast<unsigned>(hid.ctrl_type),
             name != nullptr ? name : "",
             static_cast<unsigned long>(dev.input_report_count),
             hid.needs_mapping ? 1u : 0u,
             hid.has_mapping_profile ? 1u : 0u,
             hid.database_mapping_candidate ? 1u : 0u,
             hid.signature_family);
    out.println(line);

    if (hid.mounted && hid.descriptor_layout.valid) {
      const HidDescriptorLayout& layout = hid.descriptor_layout;
      snprintf(line, sizeof(line),
               "USBLAYOUT S=%u R=%u/%u B=%u A=%u H=%u D=0x%X CRC=0x%08lX",
               slot, hid.mapping_key.report_id, layout.has_report_ids,
               layout.button_count, layout.axis_count, layout.has_hat,
               layout.dpad_mask,
               static_cast<unsigned long>(layout.descriptor_crc32));
      out.println(line);

      const uint8_t axisCount = min(layout.axis_count, HID_DECODED_AXIS_COUNT);
      for (uint8_t a = 0; a < axisCount; ++a) {
        const HidDecodedField& f = layout.axes[a];
        snprintf(line, sizeof(line),
                 "USBAXIS S=%u I=%u %X:%X O=%u/%u %ld..%ld R=%u V=%ld",
                 slot, a, f.usage_page, f.usage, f.bit_offset, f.bit_size,
                 static_cast<long>(f.logical_min),
                 static_cast<long>(f.logical_max),
                 f.report_id,
                 static_cast<long>(hid.decoded_state.axes[a]));
        out.println(line);
      }
      if (layout.has_hat) {
        const HidDecodedField& h = layout.hat;
        snprintf(line, sizeof(line),
                 "USBHAT S=%u O=%u/%u %ld..%ld R=%u V=%u",
                 slot, h.bit_offset, h.bit_size,
                 static_cast<long>(h.logical_min),
                 static_cast<long>(h.logical_max),
                 h.report_id, hid.decoded_state.hat);
        out.println(line);
      }
    }

    if (dev.last_input_report_len > 0) {
      const uint8_t rptLen = min(
          dev.last_input_report_len,
          static_cast<uint8_t>(sizeof(dev.last_input_report)));
      snprintf(line, sizeof(line), "USBRPT S=%u L=%u ",
               slot, dev.last_input_report_len);
      out.print(line);
      print_hex_bytes(out, dev.last_input_report, rptLen);
      out.println();
    }
  }
}

void inputusb_device_umount_cb(uint8_t daddr) {
  uncount_mounted_device_addr(daddr);
  rejected_hid_interfaces.forgetDevice(daddr);
  usb_input_debug.device_umount_count++;
  usb_input_debug.last_dev_addr = daddr;
  if (steam_feature_inflight_dev_addr == daddr) {
    steam_feature_inflight_dev_addr = 0;
  }
  if (gc_adapter.mounted && gc_adapter.dev_addr == daddr) {
    unmount_gc_adapter();
  }
  for (int i = 0; i < MAX_USB_DEVICES; i++) {
    if (usb_devices[i].dev_addr == daddr ||
        hid_devices[i].dev_addr == daddr) {
      clear_usb_device_slot(static_cast<uint8_t>(i));
    }
  }
}

void inputusb_hid_mount_cb(uint8_t dev_addr, uint8_t idx, uint8_t const* report_desc, uint16_t desc_len) {
  uint16_t vid, pid;
  tuh_vid_pid_get(dev_addr, &vid, &pid);
  usb_input_debug.hid_mount_count++;
  usb_input_debug.last_dev_addr = dev_addr;
  usb_input_debug.last_instance = idx;
  usb_input_debug.last_vid = vid;
  usb_input_debug.last_pid = pid;

  // A mount callback carries the descriptor and decides afresh.
  rejected_hid_interfaces.accept(dev_addr, idx);
  register_hid_device(dev_addr, idx, report_desc, desc_len);
}

void inputusb_scan_mounted_devices(void) {
  // Report writes queued by core0, and other core1-only report work, run even
  // while the bus is busy: they touch RAM only.
  service_generic_hid_reapply();
  reap_stale_bluetooth_hid_device();
  if (receiverLoaderOwnsUsbBus()) {
    return;
  }
  usb_input_debug.mounted_scan_count++;

#if defined(ADAPT_HAS_ONBOARD_USB_HUB)
  // Retry targeted recovery until the hub service accepts it. This is kept on
  // the USB-host owner core and never re-enumerates the upstream USB device.
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    if (!__atomic_load_n(&generic_hid_port_recovery_pending[slot],
                         __ATOMIC_ACQUIRE)) {
      continue;
    }
    const uint8_t port = usb_devices[slot].topology_root_port;
    if (!usb_devices[slot].connected || port < 1 || port > 4) {
      __atomic_store_n(&generic_hid_port_recovery_pending[slot], false,
                       __ATOMIC_RELEASE);
      continue;
    }
    if (usb_host_service_force_hub_port_reset(port)) {
      __atomic_store_n(&generic_hid_port_recovery_pending[slot], false,
                       __ATOMIC_RELEASE);
      __atomic_store_n(&generic_hid_report_rearm_pending[slot], false,
                       __ATOMIC_RELEASE);
    }
  }
#endif

  // A HID IN request can be rejected transiently while a cold-booted device is
  // still settling or while mapping persistence parks this core. Also mirror
  // RetroZord's 64 ms failsafe: TinyUSB can accept an IN request that never
  // produces a callback, leaving a mounted controller permanently silent.
  // Restricting either recovery to generic HID leaves dedicated Nintendo
  // devices mounted but silent until they are physically replugged.
  constexpr uint32_t kHidReportWatchdogMs = 64;
  const uint32_t now = millis();
  service_gc_adapter(now, kHidReportWatchdogMs);
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    hid_device_info_t& hid = hid_devices[slot];
    if (!hid.mounted) {
      __atomic_store_n(&generic_hid_report_rearm_pending[slot], false,
                       __ATOMIC_RELEASE);
      hid_report_last_polled_at_ms[slot] = 0;
      continue;
    }
    const bool recoveryPending = __atomic_load_n(
        &generic_hid_report_rearm_pending[slot], __ATOMIC_ACQUIRE);
    const bool watchdogDue =
        hid_report_last_polled_at_ms[slot] == 0 ||
        (now - hid_report_last_polled_at_ms[slot]) >=
            kHidReportWatchdogMs;
    if (!recoveryPending && !watchdogDue) {
      continue;
    }
    if (hub_recovery_holds(hid.dev_addr)) continue;
    const bool accepted = request_hid_report(hid.dev_addr, hid.instance);
    hid_report_last_polled_at_ms[slot] = now;
    if (recoveryPending && accepted) {
      __atomic_store_n(&generic_hid_report_rearm_pending[slot], false,
                       __ATOMIC_RELEASE);
    }
  }
  // TinyUSB can occasionally miss or delay an interface unmount behind the
  // onboard hub. Reap any record whose device address is no longer mounted so
  // the composite player allocator sees the disconnect without a reboot.
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    const uint8_t devAddr = usb_devices[slot].dev_addr != 0
        ? usb_devices[slot].dev_addr
        : hid_devices[slot].dev_addr;
    if (devAddr != 0 && !tuh_mounted(devAddr)) {
      clear_usb_device_slot(slot);
      uncount_mounted_device_addr(devAddr);
      usb_input_debug.stale_reap_count++;
    }
  }

  // Everything below may use a control transfer, and TinyUSB runs only one at
  // a time. A port recovery needs them all.
  if (usb_host_service_hub_recovery_active()) return;

  // Repeat one-shot Sony requests that can be lost: DS3 F4 until the pad
  // reports, the Bluetooth-address read until it has answered.
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    const hid_device_info_t& hid = hid_devices[slot];
    if (!hid.mounted) continue;
    const uint32_t nowMs = millis();
    if (hid.ctrl_type == CTRL_TYPE_PS3 && !usb_devices[slot].connected &&
        usb_host_input_retry::pacedRetryDue(
            ds3_enable_retry[slot], nowMs,
            usb_host_input_retry::kDs3EnableAttempts)) {
      send_ds3_enable(slot);
    }
    if ((hid.ctrl_type == CTRL_TYPE_PS3 || hid.ctrl_type == CTRL_TYPE_PS4 ||
         hid.ctrl_type == CTRL_TYPE_PS5) &&
        !usb_devices[slot].identity_valid &&
        usb_host_input_retry::pacedRetryDue(
            sony_identity_retry[slot], nowMs,
            usb_host_input_retry::kSonyIdentityAttempts)) {
      request_sony_usb_identity(slot);
    }
  }

  // A DS3 does not use inquiry-based first pairing. Program the ESP32's
  // Classic Bluetooth address into a wired controller through feature report
  // F5, then read F5 back before arming the ESP32. After unplugging it, the PS
  // button initiates the Bluetooth connection.
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    if (!hid_devices[slot].mounted ||
        hid_devices[slot].ctrl_type != CTRL_TYPE_PS3 ||
        ps3_pair_transfer_pending[slot] ||
        ps3_pair_verify_transfer_pending[slot] ||
        ps3_control_transfer_pending[slot]) {
      continue;
    }
    if (ps3_pair_retry_at_ms[slot] != 0 &&
        static_cast<uint32_t>(ps3_pair_retry_at_ms[slot] - millis() - 1u) < 100u) {
      continue;
    }

    if (ps3_pair_request_pending[slot]) {
      uint8_t* payload = ps3_pair_payload[slot];
      payload[0] = 0x01;
      payload[1] = 0x00;
      memcpy(payload + 2, ps3_pair_host_address, 6);
      const bool submitted = tuh_hid_set_report(
          hid_devices[slot].dev_addr, hid_devices[slot].instance,
          0xF5, HID_REPORT_TYPE_FEATURE, payload,
          sizeof(ps3_pair_payload[slot]));
      if (submitted) {
        usb_input_debug.ps3_pair_submit_count++;
        ps3_pair_transfer_pending[slot] = true;
        ps3_pair_request_pending[slot] = false;
      } else {
        usb_input_debug.ps3_pair_busy_count++;
        ps3_pair_retry_at_ms[slot] = millis() + 20;
      }
      break;
    }

    if (ps3_pair_verify_request_pending[slot]) {
      memset(ps3_pair_readback[slot], 0, sizeof(ps3_pair_readback[slot]));
      const bool submitted = tuh_hid_get_report(
          hid_devices[slot].dev_addr, hid_devices[slot].instance,
          0xF5, HID_REPORT_TYPE_FEATURE, ps3_pair_readback[slot],
          sizeof(ps3_pair_readback[slot]));
      if (submitted) {
        usb_input_debug.ps3_pair_read_count++;
        ps3_pair_verify_transfer_pending[slot] = true;
        ps3_pair_verify_request_pending[slot] = false;
      } else {
        usb_input_debug.ps3_pair_busy_count++;
        ps3_pair_retry_at_ms[slot] = millis() + 20;
      }
      break;
    }
  }

  for (uint8_t dev_addr = 1; dev_addr <= CFG_TUH_DEVICE_MAX; ++dev_addr) {
    if (!tuh_mounted(dev_addr)) {
      // Covers a missed unmount: the next device here decides afresh.
      rejected_hid_interfaces.forgetDevice(dev_addr);
      continue;
    }

    const uint8_t hid_count = tuh_hid_itf_get_count(dev_addr);
    usb_input_debug.last_hid_count = hid_count;
    for (uint8_t idx = 0; idx < hid_count; ++idx) {
      if (!tuh_hid_mounted(dev_addr, idx) ||
          find_device_by_addr(dev_addr, idx) >= 0 ||
          gc_adapter.matches(dev_addr, idx)) {
        continue;
      }

      if (register_hid_device(dev_addr, idx, nullptr, 0)) {
        count_mounted_device_addr(dev_addr);
        usb_input_debug.hid_recover_count++;
        usb_input_debug.last_dev_addr = dev_addr;
        usb_input_debug.last_instance = idx;
        tuh_vid_pid_get(dev_addr, &usb_input_debug.last_vid, &usb_input_debug.last_pid);
      }
    }
  }

  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    service_switch_usb_command(&hid_devices[slot]);
  }

  // Steam Controller requires periodic HID Feature reports (0x81 clear digital
  // mappings, 0x87 disable trackpad mouse emulation) to keep native vendor
  // gamepad reports streaming instead of keyboard/mouse lizard mode.
  if (steam_feature_inflight_dev_addr != 0 &&
      (!tuh_mounted(steam_feature_inflight_dev_addr) ||
       static_cast<uint32_t>(now - steam_feature_inflight_since_ms) >= 100u)) {
    steam_feature_inflight_dev_addr = 0;
  }
  if (steam_feature_inflight_dev_addr == 0) {
    for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
      const hid_device_info_t& hid = hid_devices[slot];
      if (!hid.mounted || hid.ctrl_type != CTRL_TYPE_STEAM_CONTROLLER) {
        continue;
      }
      if (!inputusb_steam_controller_next_lizard_feature(
              steam_controller_state[slot],
              hid.pid == kSteamControllerDonglePid,
              usb_devices[slot].connected,
              now,
              steam_feature_payload)) {
        continue;
      }
      usb_input_debug.report_send_count++;
      usb_input_debug.last_dev_addr = hid.dev_addr;
      usb_input_debug.last_instance = hid.instance;
      const bool submitted = tuh_hid_set_report(
          hid.dev_addr, hid.instance, 0, HID_REPORT_TYPE_FEATURE,
          steam_feature_payload, sizeof(steam_feature_payload));
      usb_input_debug.last_report_send_ok = submitted ? 1 : 0;
      if (submitted) {
        usb_input_debug.report_send_success_count++;
        steam_feature_inflight_dev_addr = hid.dev_addr;
        steam_feature_inflight_since_ms = now;
        inputusb_steam_controller_note_lizard_submitted(
            steam_controller_state[slot], now);
      } else {
        usb_input_debug.report_send_fail_count++;
      }
      break;
    }
  }

  // Nintendo feedback uses two frequency bands. The standard Switch report
  // carries the same low/high mix to both HD-rumble actuators, while Switch 2
  // uses its newer 64-byte dual-actuator packet over the vendor bulk endpoint.
  const uint32_t nowMs = millis();
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    usb_input_device_t& device = usb_devices[slot];
    if (!device.connected ||
        device.report.CONFIG.DEVICE_TYPE != DEVICE_TYPE_SWITCH) {
      continue;
    }
    const bool switch2 = device.vid == VID_NINTENDO &&
                         device.pid == PID_SWITCH2_PRO;
    const uint32_t refreshMs = switch2 ? 12u : 50u;
    const bool active = switch_pending_rumble_left[slot] != 0 ||
                        switch_pending_rumble_right[slot] != 0;
    if (!switch_rumble_dirty[slot] &&
        (!active ||
         nowMs - switch_rumble_last_sent_ms[slot] < refreshMs)) {
      continue;
    }
    if (!switch2 && switch_rumble_initialized[slot] &&
        nowMs - switch_rumble_last_sent_ms[slot] < 30u) {
      continue;
    }

    bool submitted = false;
    if (switch2) {
#if defined(ENABLE_USB_XINPUT_HOST) || defined(ENABLE_USB_XINPUT_AUTH_HOST)
      submitted = usb_xinput_host_send_switch2_rumble(
          device.dev_addr, 0,
          switch_pending_rumble_left[slot],
          switch_pending_rumble_right[slot]);
#endif
    } else if (hid_devices[slot].mounted) {
      submitted = send_switch_usb_rumble(
          &hid_devices[slot],
          switch_pending_rumble_left[slot],
          switch_pending_rumble_right[slot]);
    }

    if (submitted && !switch2) {
      // The RP2040 PIO host backend can complete interrupt OUT transfers
      // without forwarding tuh_hid_report_sent_cb. Queue acceptance is the
      // portable completion boundary; periodic active refreshes will retry
      // naturally whenever the endpoint reports busy.
      device.switch_rumble_submit_count++;
      device.switch_rumble_success_count++;
      complete_switch_rumble_transfer(
          slot, switch_pending_rumble_left[slot],
          switch_pending_rumble_right[slot], true);
    }
  }

#if defined(ENABLE_USB_XINPUT_HOST) || defined(ENABLE_USB_XINPUT_AUTH_HOST)
  // This runs beside USBHost.task() on core 1. Keep all XUSB OUT endpoint
  // work here; the input poller on core 0 only updates pending rumble state.
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    usb_input_device_t& device = usb_devices[slot];
    if (device.dev_addr == 0 ||
        (device.report.CONFIG.DEVICE_TYPE != DEVICE_TYPE_XINPUT &&
         device.report.CONFIG.DEVICE_TYPE != DEVICE_TYPE_XID)) {
      continue;
    }

    const uint8_t hostType =
        usb_xinput_host_type(device.dev_addr, device.instance);
    if (hostType == USB_XINPUT_HOST_XBOX360_WIRELESS) {
      // The composite assigns the real player after the slot appears, and
      // can change it later; the quadrant follows it.
      const uint8_t logical = usb_logical_player[slot] == CONTROLLER_FEEDBACK_NO_PLAYER
          ? usb_host_input_retry::kXusbLedOff : usb_logical_player[slot] & 0x03u;
      if (usb_host_input_retry::xusbWirelessLedDue(
              xusb_init_phase[slot], xusb_led_sent_player[slot], logical)) {
        const uint8_t ledReport[12] = {
            0x00, 0x00, 0x08,
            static_cast<uint8_t>(logical == usb_host_input_retry::kXusbLedOff ? 0x40u : 0x46u + logical),
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        };
        if (usb_xinput_host_send_report(device.dev_addr, device.instance,
                                        ledReport, sizeof(ledReport))) {
          xusb_init_phase[slot] = 0;
          xusb_led_sent_player[slot] = logical;
        }
        continue;
      }
      if (device.connected && xusb_rumble_dirty[slot]) {
        const uint8_t rumbleReport[12] = {
            0x00, 0x01, 0x0F, 0xC0, 0x00,
            xusb_pending_rumble_left[slot],
            xusb_pending_rumble_right[slot],
            0x00, 0x00, 0x00, 0x00, 0x00,
        };
        if (usb_xinput_host_send_report(device.dev_addr, device.instance,
                                        rumbleReport,
                                        sizeof(rumbleReport))) {
          xusb_last_rumble_left[slot] = xusb_pending_rumble_left[slot];
          xusb_last_rumble_right[slot] = xusb_pending_rumble_right[slot];
          xusb_rumble_initialized[slot] = true;
          xusb_rumble_dirty[slot] = false;
        }
      }
      continue;
    }
    if (hostType == USB_XINPUT_HOST_XBOXONE) {
      if (xusb_init_phase[slot] == 1 &&
          usb_xinput_host_start(device.dev_addr, device.instance)) {
        xusb_init_phase[slot] = 0;
      }
      if (xusb_init_phase[slot] == 0 && device.connected &&
          xusb_rumble_dirty[slot] &&
          usb_xinput_host_send_xgip_rumble(
              device.dev_addr, device.instance,
              xusb_pending_rumble_left[slot],
              xusb_pending_rumble_right[slot])) {
        xusb_last_rumble_left[slot] = xusb_pending_rumble_left[slot];
        xusb_last_rumble_right[slot] = xusb_pending_rumble_right[slot];
        xusb_rumble_initialized[slot] = true;
        xusb_rumble_dirty[slot] = false;
      }
      continue;
    }

    if (hostType == USB_XINPUT_HOST_XBOX_CLASSIC) {
      if (device.connected && xusb_rumble_dirty[slot] &&
          usb_xinput_host_send_xid_rumble(
              device.dev_addr, device.instance,
              xusb_pending_rumble_left[slot],
              xusb_pending_rumble_right[slot])) {
        xusb_last_rumble_left[slot] = xusb_pending_rumble_left[slot];
        xusb_last_rumble_right[slot] = xusb_pending_rumble_right[slot];
        xusb_rumble_initialized[slot] = true;
        xusb_rumble_dirty[slot] = false;
      }
      continue;
    }

    if (xusb_init_phase[slot] == 1) {
      if (usb_xinput_host_start(device.dev_addr, device.instance)) {
        xusb_init_phase[slot] = 2;
      }
      continue;
    }

    if (xusb_init_phase[slot] == 2) {
      const uint8_t ledReport[3] = {0x01, 0x03, 0x00};
      if (usb_xinput_host_send_report(device.dev_addr, device.instance,
                                      ledReport, sizeof(ledReport))) {
        xusb_init_phase[slot] = 3;
      }
      continue;
    }

    if (xusb_init_phase[slot] == 3) {
      const uint8_t stopReport[8] = {0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
      if (usb_xinput_host_send_report(device.dev_addr, device.instance,
                                      stopReport, sizeof(stopReport))) {
        xusb_init_phase[slot] = 0;
        xusb_last_rumble_left[slot] = 0;
        xusb_last_rumble_right[slot] = 0;
        xusb_rumble_initialized[slot] = true;
      }
      continue;
    }

    if (device.connected && xusb_rumble_dirty[slot]) {
      const uint8_t rumbleReport[8] = {
          0x00, 0x08, 0x00,
          xusb_pending_rumble_left[slot],
          xusb_pending_rumble_right[slot],
          0x00, 0x00, 0x00,
      };
      if (usb_xinput_host_send_report(device.dev_addr, device.instance,
                                      rumbleReport, sizeof(rumbleReport))) {
        xusb_last_rumble_left[slot] = xusb_pending_rumble_left[slot];
        xusb_last_rumble_right[slot] = xusb_pending_rumble_right[slot];
        xusb_rumble_initialized[slot] = true;
        xusb_rumble_dirty[slot] = false;
      }
    }
  }
#endif

  // PlayStation feedback. DS4/DualSense use their interrupt OUT endpoint.
  // A native DS3 commonly exposes only interrupt IN, so its output report must
  // use a control SET_REPORT transfer with a buffer that remains alive until
  // the asynchronous completion callback.
  for (uint8_t slot = 0; slot < MAX_USB_DEVICES; ++slot) {
    usb_input_device_t& device = usb_devices[slot];
    const uint8_t deviceType = device.report.CONFIG.DEVICE_TYPE;
    if (!device.connected || !ps4_rumble_dirty[slot] ||
        (deviceType != DEVICE_TYPE_PS3 && deviceType != DEVICE_TYPE_PS4 &&
         deviceType != DEVICE_TYPE_PS5) ||
        !hid_devices[slot].mounted) {
      continue;
    }

    bool submitted = false;
    bool dualSenseOwnershipHandshake = false;
    usb_input_debug.ps4_rumble_submit_count++;

    if (deviceType == DEVICE_TYPE_PS4) {
      // DS4 USB report 0x05: valid flags, weak/right, strong/left, RGB.
      uint8_t payload[31] = {};
      payload[0] = 0x03;
      payload[3] = ps4_pending_rumble_right[slot];
      payload[4] = ps4_pending_rumble_left[slot];
      payload[5] = ps4_pending_led_r[slot];
      payload[6] = ps4_pending_led_g[slot];
      payload[7] = ps4_pending_led_b[slot];
      submitted = send_hid_report(device.dev_addr, device.instance, 0x05,
                                  payload, sizeof(payload));
    } else if (deviceType == DEVICE_TYPE_PS5) {
      // DualSense USB report 0x02. Linux hid-playstation first sends a
      // one-shot lightbar ownership handshake, then sends normal feedback in
      // a separate packet. Combining setup and RGB/player flags causes the
      // controller to flash its startup mask and then ignore Adapt's mask.
      uint8_t payload[47] = {};
      if (!dualsense_led_ownership_initialized[slot]) {
        payload[38] = 0x02;  // valid_flag2: lightbar setup control.
        payload[41] = 0x02;  // lightbar_setup: claim LED ownership.
        dualSenseOwnershipHandshake = true;
      } else {
        payload[0] = 0x03;
        payload[1] = 0x14;
        payload[2] = ps4_pending_rumble_right[slot];
        payload[3] = ps4_pending_rumble_left[slot];
        payload[43] = ps4_pending_player_leds[slot];
        payload[44] = ps4_pending_led_r[slot];
        payload[45] = ps4_pending_led_g[slot];
        payload[46] = ps4_pending_led_b[slot];
      }
      submitted = send_hid_report(device.dev_addr, device.instance, 0x02,
                                  payload, sizeof(payload));
    } else {
      if (ps3_control_transfer_pending[slot] ||
          ps3_pair_transfer_pending[slot] ||
          ps3_pair_verify_transfer_pending[slot] ||
          ps3_pair_request_pending[slot] ||
          ps3_pair_verify_request_pending[slot]) {
        continue;
      }
      // Sixaxis/DualShock 3 report 0x01. DS3 exposes numbered LEDs rather than
      // RGB; translate the logical P1-P4 assignment into its LED bitmap.
      uint8_t* payload = ps3_control_payload[slot];
      static const uint8_t kDs3OutputTemplate[48] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0xFF, 0x27, 0x10, 0x00, 0x32, 0xFF,
        0x27, 0x10, 0x00, 0x32, 0xFF, 0x27, 0x10, 0x00,
        0x32, 0xFF, 0x27, 0x10, 0x00, 0x32, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      };
      memcpy(payload, kDs3OutputTemplate, sizeof(kDs3OutputTemplate));
      payload[1] = 0xFE;
      payload[2] = ps4_pending_rumble_right[slot] != 0 ? 1 : 0;
      payload[3] = 0xFE;
      payload[4] = ps4_pending_rumble_left[slot];
      const uint8_t logical = usb_logical_player[slot];
      payload[9] = (logical == CONTROLLER_FEEDBACK_NO_PLAYER || controllerLedMode() == CONTROLLER_LED_OFF)
          ? 0
          : static_cast<uint8_t>(0x02u << logical);
      usb_input_debug.report_send_count++;
      usb_input_debug.last_dev_addr = device.dev_addr;
      usb_input_debug.last_instance = device.instance;
      submitted = tuh_hid_set_report(
          device.dev_addr, device.instance, 0x01, HID_REPORT_TYPE_OUTPUT,
          payload, sizeof(ps3_control_payload[slot]));
      usb_input_debug.last_report_send_ok = submitted ? 1 : 0;
      if (submitted) {
        ps3_control_transfer_pending[slot] = true;
        usb_input_debug.report_send_success_count++;
      } else {
        usb_input_debug.report_send_fail_count++;
      }
    }

    if (deviceType == DEVICE_TYPE_PS5 && dualSenseOwnershipHandshake) {
      if (submitted) {
        dualsense_led_ownership_initialized[slot] = true;
        // Keep normal rumble/player/RGB feedback pending for the next report.
        ps4_rumble_dirty[slot] = true;
        usb_input_debug.ps4_rumble_success_count++;
      } else {
        usb_input_debug.ps4_rumble_fail_count++;
      }
      continue;
    }

    if (deviceType == DEVICE_TYPE_PS3) {
      if (!submitted) {
        usb_input_debug.ps4_rumble_fail_count++;
      }
    } else if (submitted) {
      ps4_last_rumble_left[slot] = ps4_pending_rumble_left[slot];
      ps4_last_rumble_right[slot] = ps4_pending_rumble_right[slot];
      ps4_last_led_r[slot] = ps4_pending_led_r[slot];
      ps4_last_led_g[slot] = ps4_pending_led_g[slot];
      ps4_last_led_b[slot] = ps4_pending_led_b[slot];
      ps4_last_player_leds[slot] = ps4_pending_player_leds[slot];
      ps4_rumble_initialized[slot] = true;
      ps4_rumble_dirty[slot] = false;
      usb_input_debug.ps4_rumble_success_count++;
      usb_input_debug.last_ps4_rumble_left = ps4_last_rumble_left[slot];
      usb_input_debug.last_ps4_rumble_right = ps4_last_rumble_right[slot];
    } else {
      usb_input_debug.ps4_rumble_fail_count++;
    }
  }
}

void inputusb_hid_umount_cb(uint8_t dev_addr, uint8_t idx) {
  usb_input_debug.hid_umount_count++;
  usb_input_debug.last_dev_addr = dev_addr;
  usb_input_debug.last_instance = idx;
  if (gc_adapter.matches(dev_addr, idx)) {
    unmount_gc_adapter();
    return;
  }
  int slot = find_device_by_addr(dev_addr, idx);
  if (slot >= 0) {
    clear_usb_device_slot(static_cast<uint8_t>(slot));
  }
}

void inputusb_hid_report_received_cb(uint8_t dev_addr, uint8_t idx, uint8_t const* report, uint16_t len) {
  usb_input_debug.report_count++;
  usb_input_debug.last_dev_addr = dev_addr;
  usb_input_debug.last_instance = idx;
  usb_input_debug.last_report_len = (len > 255) ? 255 : (uint8_t)len;
  if (gc_adapter.matches(dev_addr, idx)) {
    process_gc_adapter_report(report, len);
    gc_adapter.last_polled_at_ms = millis();
    if (receiverLoaderOwnsUsbBus() ||
        hub_recovery_holds(dev_addr) ||
        !request_hid_report(dev_addr, idx)) {
      __atomic_store_n(&gc_adapter_report_rearm_pending, true, __ATOMIC_RELEASE);
    } else {
      __atomic_store_n(&gc_adapter_report_rearm_pending, false, __ATOMIC_RELEASE);
    }
    return;
  }
  int slot = find_device_by_addr(dev_addr, idx);
  hid_device_info_t* hid = find_hid_device(dev_addr, idx);

  if (slot >= 0 && hid) {
    UsbLatencyDecodeScope latencyDecode(
        static_cast<uint8_t>(slot),
        latency_input_class_for_hid(*hid));
    usb_input_device_t& device = usb_devices[slot];
    record_input_report_timing(static_cast<uint8_t>(slot));
    if (report != nullptr && len > 0) {
      const uint8_t nextReportLength =
          static_cast<uint8_t>(min(len, static_cast<uint16_t>(
              sizeof(device.last_input_report))));
#ifdef ENABLE_HID_COMPAT_CAPTURE
      const bool captureReportChanged =
          nextReportLength != device.last_input_report_len ||
          memcmp(device.last_input_report, report, nextReportLength) != 0;
#endif
      device.last_input_report_len = nextReportLength;
      memcpy(device.last_input_report, report, device.last_input_report_len);
#ifdef ENABLE_HID_COMPAT_CAPTURE
      if (captureReportChanged) {
        __atomic_add_fetch(&hid->capture_report_sequence, 1u,
                           __ATOMIC_RELEASE);
      }
#endif
    }

    // Decoders clear and refill their output, so decode into a copy of the
    // current report and publish it in one write (usb_report_snapshot.h).
    usb_input_report_t staged = usb_devices[slot].report;
    usb_input_report_t* out = &staged;
    const bool consumedForInit =
        process_switch_usb_init_report(hid, report, len);
    const bool consumedForFeedback =
        !consumedForInit &&
        process_switch_usb_feedback_report(hid, report, len);

    if (!consumedForFeedback && !consumedForInit) {
      const bool switchController =
          is_switch_usb_init_controller(hid->ctrl_type);
      const bool switchInitResponse =
          switchController && report != nullptr && len > 0 &&
          report[0] == 0x81;
      const bool switchInputReport =
          switchController && report != nullptr && len > 0 &&
          (report[0] == 0x30 || report[0] == 0x3F);
      const bool switch2Report =
          hid->ctrl_type == CTRL_TYPE_SWITCH2_PRO &&
          inputusb_is_switch2_input_report(report, len);
      SteamControllerReportResult steamResult = STEAM_CONTROLLER_REPORT_IGNORED;
      if (hid->ctrl_type == CTRL_TYPE_STEAM_CONTROLLER) {
        steamResult = inputusb_process_steam_controller_report(
            steam_controller_state[slot], report, len, millis(), out);
      }
#if defined(ADAPT_FEATURE_DAPTOR_D9)
      const bool controllerKnown =
          !hid->daptor_d9 ||
          follow_daptor_d9_controller(static_cast<uint8_t>(slot), report, len);
#else
      constexpr bool controllerKnown = true;
#endif
      const bool controllerReport =
          report != nullptr && len > 0 && controllerKnown &&
          !switchInitResponse &&
          (!switchController || switchInputReport) &&
          (hid->ctrl_type != CTRL_TYPE_SWITCH2_PRO || switch2Report) &&
          (hid->ctrl_type != CTRL_TYPE_STEAM_CONTROLLER ||
           steamResult == STEAM_CONTROLLER_REPORT_INPUT);
      switch (hid->ctrl_type) {
        case CTRL_TYPE_PS3:
          parse_ps3_report(report, len, out);
          break;
        case CTRL_TYPE_PS4:
          parse_ps4_report(report, len, out);
          break;
        case CTRL_TYPE_PS5:
          parse_ps5_report(report, len, out);
          break;
        case CTRL_TYPE_SWITCH_PRO:
        case CTRL_TYPE_SWITCH_JOYCON:
          if (switchInputReport) {
            parse_switch_pro_report(report, len, hid->switch_stick_calib, out);
          }
          break;
        case CTRL_TYPE_SWITCH2_PRO:
          if (switch2Report) {
            inputusb_decode_switch2_input_report(report, len, out);
          }
          break;
        case CTRL_TYPE_SWITCH_NSO:
          if (inputusb_is_switch_nso_input_report(report, len)) {
            inputusb_decode_switch_nso_input_report(
                report, len, hid->pid, hid->switch_stick_calib, out);
          }
          break;
        case CTRL_TYPE_PS_CLASSIC:
        case CTRL_TYPE_GENESIS_MINI:
          inputusb_decode_mini_console_report(
              hid->vid, hid->pid, report, len, out);
          break;
        case CTRL_TYPE_SONIK_DINPUT:
          inputusb_decode_sonik_dinput_report(
              hid->vid, hid->pid, report, len, out);
          break;
        case CTRL_TYPE_STEAM_CONTROLLER:
          if (steamResult == STEAM_CONTROLLER_REPORT_DISCONNECTED) {
            memset(out, 0, sizeof(*out));
            out->CONFIG.DEVICE_TYPE = DEVICE_TYPE_DUALSTICK;
            out->CONFIG.HAS_BTN_HOME = 1;
            usb_devices[slot].connected = false;
          }
          break;
        default:
          if (hid->descriptor_layout.valid) {
            HidDecodedState decoded{};
            if (hidDecodeInputReport(hid->descriptor_layout, report, len,
                                     decoded) &&
                decoded.report_id == hid->mapping_key.report_id) {
              genericHidApplyDecodedStateQuirks(
                  hid->quirk_context, hid->descriptor_layout, decoded);
              hid->decoded_state = decoded;
              hidApplyMappingProfile(hid->descriptor_layout,
                                     hid->decoded_state,
                                     hid->mapping_profile, *out);
            }
          } else {
            parse_legacy_generic_hid_report(report, len, out, hid->has_report_id);
          }
          if (is_hori_octa_pro(hid->vid, hid->pid)) {
            const uint8_t* body;
            uint16_t bodyLength;
            if (sonyUsbNumberedInputBody(report, len, body, bodyLength)) {
              decodeHoriOctaUsbTouch(body, bodyLength, hid->pid, out->touch);
            }
          }
          break;
      }
      publish_device_report(static_cast<uint8_t>(slot), staged);
      // Connected only after the decoded report is in place, so the first
      // frame of a new controller already carries its state.
      if (controllerReport) {
        mark_device_connected(slot);
      }
    }
  }

  const int rearmedSlot = find_device_by_addr(dev_addr, idx);
  if (rearmedSlot >= 0) {
    hid_report_last_polled_at_ms[rearmedSlot] = millis();
  }
  if (receiverLoaderOwnsUsbBus() ||
      hub_recovery_holds(dev_addr)) {
    if (rearmedSlot >= 0) {
      __atomic_store_n(&generic_hid_report_rearm_pending[rearmedSlot], true,
                       __ATOMIC_RELEASE);
    }
  } else {
    const bool rearmed = request_hid_report(dev_addr, idx);
    if (rearmedSlot >= 0) {
      __atomic_store_n(&generic_hid_report_rearm_pending[rearmedSlot], false,
                       __ATOMIC_RELEASE);
      if (!rearmed) {
        __atomic_store_n(&generic_hid_report_rearm_pending[rearmedSlot], true,
                         __ATOMIC_RELEASE);
      }
    }
  }
}

void inputusb_hid_report_sent_cb(uint8_t dev_addr, uint8_t idx,
                                 uint8_t const* report, uint16_t len) {
  hid_device_info_t* hid = find_hid_device(dev_addr, idx);
  if (hid != nullptr && hid->switch_usb_rumble_enable_pending) {
    const bool transferFailed = len == 0;
    const bool rumbleEnableReport =
        len >= 11 && report != nullptr &&
        report[0] == 0x01 && report[10] == 0x48;
    if (transferFailed || rumbleEnableReport) {
      // Keep waiting after a successful USB transfer; report 0x21 is the
      // authoritative controller ACK. A failed transfer can retry immediately
      // after the normal Switch write-rate guard.
      if (transferFailed) {
        hid->switch_usb_rumble_enable_pending = false;
        hid->switch_usb_rumble_enabled = false;
        hid->switch_usb_rumble_retry_at_ms = millis() + 30u;
        const uint8_t switchSlot = switch_usb_init_slot(hid);
        if (switchSlot < MAX_USB_DEVICES) {
          usb_devices[switchSlot].switch_rumble_enabled = 0;
          usb_devices[switchSlot].switch_rumble_enable_pending = 0;
          usb_devices[switchSlot].switch_rumble_enable_fail_count++;
        }
      }
      return;
    }
  }
  (void)dev_addr;
  (void)idx;
  (void)report;
  (void)len;
}

void inputusb_hid_set_report_complete_cb(uint8_t dev_addr, uint8_t idx,
                                         uint8_t report_id,
                                         uint8_t report_type, uint16_t len) {
  if (report_type == HID_REPORT_TYPE_FEATURE && report_id == 0 &&
      dev_addr == steam_feature_inflight_dev_addr) {
    steam_feature_inflight_dev_addr = 0;
  }
  const int slot = find_device_by_addr(dev_addr, idx);
  if (slot < 0) {
    return;
  }

  if (report_id == 0xF5 && report_type == HID_REPORT_TYPE_FEATURE &&
      ps3_pair_transfer_pending[slot]) {
    ps3_pair_transfer_pending[slot] = false;
    if (len == sizeof(ps3_pair_payload[slot])) {
      usb_input_debug.ps3_pair_success_count++;
      ps3_pair_verify_request_pending[slot] = true;
      ps3_pair_retry_at_ms[slot] = millis() + 5;
    } else {
      usb_input_debug.ps3_pair_fail_count++;
      ps3_pair_request_pending[slot] = true;
      ps3_pair_retry_at_ms[slot] = millis() + 100;
    }
    return;
  }

  if (report_id != 0x01 ||
      report_type != HID_REPORT_TYPE_OUTPUT ||
      usb_devices[slot].report.CONFIG.DEVICE_TYPE != DEVICE_TYPE_PS3 ||
      !ps3_control_transfer_pending[slot]) {
    return;
  }

  ps3_control_transfer_pending[slot] = false;
  if (len == 0) {
    usb_input_debug.ps4_rumble_fail_count++;
    return;
  }

  ps4_last_rumble_left[slot] = ps4_pending_rumble_left[slot];
  ps4_last_rumble_right[slot] = ps4_pending_rumble_right[slot];
  ps4_last_player_leds[slot] = ps4_pending_player_leds[slot];
  ps4_rumble_initialized[slot] = true;
  ps4_rumble_dirty[slot] = false;
  usb_input_debug.ps4_rumble_success_count++;
  usb_input_debug.last_ps4_rumble_left = ps4_last_rumble_left[slot];
  usb_input_debug.last_ps4_rumble_right = ps4_last_rumble_right[slot];
}

void inputusb_switch2_rumble_complete_cb(uint8_t dev_addr, uint8_t instance,
                                         uint8_t left, uint8_t right,
                                         bool success) {
  const int slot = find_device_by_addr(dev_addr, instance);
  if (slot < 0 ||
      usb_devices[slot].report.CONFIG.DEVICE_TYPE != DEVICE_TYPE_SWITCH) {
    return;
  }
  complete_switch_rumble_transfer(static_cast<uint8_t>(slot), left, right,
                                  success);
}

void inputusb_hid_get_report_response(uint8_t dev_addr, uint8_t idx,
                                      uint8_t report_id,
                                      uint8_t const* report, uint16_t len) {
  const int slot = find_device_by_addr(dev_addr, idx);
  if (slot < 0 || report == nullptr) return;
  if (report_id == 0xF5 && ps3_pair_verify_transfer_pending[slot]) {
    ps3_pair_verify_transfer_pending[slot] = false;
    // This transfer was submitted directly on the host core, so its result is
    // in the persistent per-slot buffer rather than out_report.c's queue buffer.
    const uint8_t* pairReport = ps3_pair_readback[slot];
    memset(usb_input_debug.ps3_pair_readback, 0,
           sizeof(usb_input_debug.ps3_pair_readback));
    memcpy(usb_input_debug.ps3_pair_readback, pairReport,
           len < sizeof(usb_input_debug.ps3_pair_readback)
               ? len
               : sizeof(usb_input_debug.ps3_pair_readback));
    const bool verified =
        len >= sizeof(ps3_pair_readback[slot]) &&
        pairReport[0] == 0x01 && pairReport[1] == 0x00 &&
        memcmp(pairReport + 2, ps3_pair_host_address, 6) == 0;
    ps3_pair_verified[slot] = verified;
    if (verified) {
      usb_input_debug.ps3_pair_verify_count++;
    } else {
      usb_input_debug.ps3_pair_verify_fail_count++;
      ps3_pair_request_pending[slot] = true;
      ps3_pair_retry_at_ms[slot] = millis() + 100;
    }
    return;
  }
  const uint8_t deviceType = usb_devices[slot].report.CONFIG.DEVICE_TYPE;
  if (deviceType == DEVICE_TYPE_PS3 && report_id == 0xF2) {
    usb_devices[slot].identity_valid =
        usbBtExtractDs3UsbIdentity(report, len,
                                  usb_devices[slot].identity_addr);
    return;
  }
  const bool expected =
      (deviceType == DEVICE_TYPE_PS4 && report_id == 0x12) ||
      (deviceType == DEVICE_TYPE_PS5 && report_id == 0x09);
  if (!expected) return;

  const uint16_t offset =
      len >= 7 && report[0] == report_id ? 1u : 0u;
  if (len < offset + 6u) return;
  bool anyNonzero = false;
  bool anyNotFf = false;
  for (uint8_t i = 0; i < 6; ++i) {
    const uint8_t value = report[offset + i];
    anyNonzero |= value != 0;
    anyNotFf |= value != 0xFF;
  }
  if (!anyNonzero || !anyNotFf) return;
  memcpy(usb_devices[slot].identity_addr, report + offset,
         sizeof(usb_devices[slot].identity_addr));
  usb_devices[slot].identity_valid = true;
}

void inputusb_xusb_mount_cb(uint8_t dev_addr, uint8_t instance, uint8_t subtype) {
  usb_input_debug.xusb_mount_count++;
  usb_input_debug.last_dev_addr = dev_addr;
  usb_input_debug.last_instance = instance;
  tuh_vid_pid_get(dev_addr, &usb_input_debug.last_vid, &usb_input_debug.last_pid);
  drop_hid_interfaces_beside_xbox(dev_addr);

  int slot = find_device_by_addr(dev_addr, instance);
  if (slot >= 0) {
    clear_usb_device_slot(static_cast<uint8_t>(slot));
    usb_input_debug.mount_replace_count++;
  } else {
    slot = slot_for_new_device(dev_addr);
  }
  if (slot < 0) {
    return;
  }

  UsbDeviceReportWrite write(static_cast<uint8_t>(slot));
  usb_devices[slot].dev_addr = dev_addr;
  usb_devices[slot].instance = instance;
  usb_devices[slot].vid = usb_input_debug.last_vid;
  usb_devices[slot].pid = usb_input_debug.last_pid;
  usb_devices[slot].bcd_device = inputusb_device_bcd(dev_addr);
  set_device_topology(slot, dev_addr, instance);
  classify_kk2_xinput_display_identity(static_cast<uint8_t>(slot), subtype);
  usb_devices[slot].report.CONFIG.DEVICE_TYPE = DEVICE_TYPE_XINPUT;
  usb_devices[slot].report.CONFIG.HAS_ANALOG_TRIGGERS = 1;
  usb_devices[slot].report.CONFIG.HAS_BTN_HOME = 1;
  usb_devices[slot].connected = false;
  clear_xusb_slot_runtime(slot);
  clear_ps4_slot_runtime(slot);
  xusb_init_phase[slot] = 1;
  (void)subtype;
}

void inputusb_xusb_umount_cb(uint8_t dev_addr, uint8_t instance) {
  usb_input_debug.xusb_umount_count++;
  usb_input_debug.last_dev_addr = dev_addr;
  usb_input_debug.last_instance = instance;
  const int slot = find_device_by_addr(dev_addr, instance);
  if (slot < 0) {
    return;
  }
  clear_usb_device_slot(static_cast<uint8_t>(slot));
}

static int16_t read_xusb_axis(const uint8_t* data) {
  return static_cast<int16_t>(static_cast<uint16_t>(data[0]) |
                              (static_cast<uint16_t>(data[1]) << 8));
}

static int16_t invert_xusb_y_axis(int16_t value) {
  return value == INT16_MIN ? INT16_MAX : static_cast<int16_t>(-value);
}

void inputusb_xusb_report_received_cb(uint8_t dev_addr, uint8_t instance,
                                     uint8_t const* report, uint16_t len) {
  usb_input_debug.xusb_report_count++;
  usb_input_debug.report_count++;
  usb_input_debug.last_dev_addr = dev_addr;
  usb_input_debug.last_instance = instance;
  usb_input_debug.last_report_len = (len > 255) ? 255 : static_cast<uint8_t>(len);
  memset(usb_input_debug.last_report_head, 0, sizeof(usb_input_debug.last_report_head));
  if (report != nullptr && len > 0) {
    const uint16_t copyLen = min(len, static_cast<uint16_t>(sizeof(usb_input_debug.last_report_head)));
    memcpy(usb_input_debug.last_report_head, report, copyLen);
  }

  // Xbox 360 controller input is a 20-byte report. Accept the 14-byte state
  // prefix so compatible receivers that trim the reserved tail still work.
  if (report == nullptr || len < 14 || report[0] != 0x00 || report[1] < 14) {
    return;
  }

  const int slot = find_device_by_addr(dev_addr, instance);
  if (slot < 0) {
    return;
  }

  UsbLatencyDecodeScope latencyDecode(
      static_cast<uint8_t>(slot), USB_LATENCY_INPUT_NATIVE);
  record_input_report_timing(static_cast<uint8_t>(slot));

  usb_input_report_t parsed = {};
  const uint8_t buttons1 = report[2];
  const uint8_t buttons2 = report[3];
  parsed.PAD_U = (buttons1 >> 0) & 1;
  parsed.PAD_D = (buttons1 >> 1) & 1;
  parsed.PAD_L = (buttons1 >> 2) & 1;
  parsed.PAD_R = (buttons1 >> 3) & 1;
  parsed.START = (buttons1 >> 4) & 1;
  parsed.SELECT = (buttons1 >> 5) & 1;
  parsed.L3 = (buttons1 >> 6) & 1;
  parsed.R3 = (buttons1 >> 7) & 1;
  parsed.L1 = (buttons2 >> 0) & 1;
  parsed.R1 = (buttons2 >> 1) & 1;
  parsed.HOME = (buttons2 >> 2) & 1;
  parsed.A = (buttons2 >> 4) & 1;
  parsed.B = (buttons2 >> 5) & 1;
  parsed.X = (buttons2 >> 6) & 1;
  parsed.Y = (buttons2 >> 7) & 1;
  parsed.ANALOG_L2.value = report[4];
  parsed.ANALOG_L2.precision = 8;
  parsed.ANALOG_R2.value = report[5];
  parsed.ANALOG_R2.precision = 8;
  parsed.L2 = report[4] > 0;
  parsed.R2 = report[5] > 0;
  parsed.LX.value = read_xusb_axis(&report[6]);
  parsed.LX.precision = 16;
  parsed.LY.value = invert_xusb_y_axis(read_xusb_axis(&report[8]));
  parsed.LY.precision = 16;
  parsed.RX.value = read_xusb_axis(&report[10]);
  parsed.RX.precision = 16;
  parsed.RY.value = invert_xusb_y_axis(read_xusb_axis(&report[12]));
  parsed.RY.precision = 16;
  parsed.CONFIG.DEVICE_TYPE = DEVICE_TYPE_XINPUT;
  parsed.CONFIG.HAS_ANALOG_TRIGGERS = 1;
  parsed.CONFIG.HAS_BTN_HOME = 1;

  publish_device_report(static_cast<uint8_t>(slot), parsed);
  mark_device_connected(slot);
}

void inputusb_xusb_wireless_report_received_cb(
    uint8_t dev_addr, uint8_t instance, uint8_t const* report,
    uint16_t len) {
  const auto kind = classifyXusbWirelessReport(report, len);
  if (kind == XusbWirelessReport::Ignore) {
#ifdef ENABLE_XUSB_RECEIVER_COMPARE
    if (xusb_compare::mountOnPresence() && report != nullptr && len >= 2 &&
        (report[0] & 0x08u) != 0 && (report[1] & 0x80u) != 0) {
      int slot = find_device_by_addr(dev_addr, instance);
      if (slot < 0) {
        inputusb_xusb_mount_cb(dev_addr, instance, 0x01);
        slot = find_device_by_addr(dev_addr, instance);
        if (slot >= 0) {
          xusb_init_phase[slot] = 1;
          usb_input_report_t neutral = {};
          neutral.ANALOG_L2.precision = 8;
          neutral.ANALOG_R2.precision = 8;
          neutral.LX.precision = 16;
          neutral.LY.precision = 16;
          neutral.RX.precision = 16;
          neutral.RY.precision = 16;
          neutral.CONFIG.DEVICE_TYPE = DEVICE_TYPE_XINPUT;
          neutral.CONFIG.HAS_ANALOG_TRIGGERS = 1;
          neutral.CONFIG.HAS_BTN_HOME = 1;
          publish_device_report(static_cast<uint8_t>(slot), neutral);
          mark_device_connected(slot);
        }
      } else if (!usb_devices[slot].connected) {
        xusb_init_phase[slot] = 1;
        mark_device_connected(slot);
      }
    }
#endif
    return;
  }
  if (kind == XusbWirelessReport::Disconnect) {
    const int disconnectedSlot = find_device_by_addr(dev_addr, instance);
    if (disconnectedSlot >= 0) {
#ifdef ENABLE_XUSB_DISCONNECT_TRACE
      const auto& device = usb_devices[disconnectedSlot];
      if (device.connected) {
        xusb_disconnect_trace::record(millis(), device.vid, device.pid, dev_addr,
                                      instance, disconnectedSlot, report, len);
      }
#endif
      clear_usb_device_slot(static_cast<uint8_t>(disconnectedSlot));
    }
    return;
  }

  int slot = find_device_by_addr(dev_addr, instance);
  if (slot < 0) {
    inputusb_xusb_mount_cb(dev_addr, instance, 0x01);
    slot = find_device_by_addr(dev_addr, instance);
    if (slot < 0) {
      return;
    }
    // Receiver slots use their own LED and rumble packets, so skip the wired
    // vendor-control and output initialization sequence.
    xusb_init_phase[slot] = 1;
  }
  inputusb_xusb_report_received_cb(dev_addr, instance, report + 4, len - 4);
}

void inputusb_xgip_mount_cb(uint8_t dev_addr, uint8_t instance,
                            uint8_t subtype) {
  usb_input_debug.xgip_mount_count++;
  usb_input_debug.last_dev_addr = dev_addr;
  usb_input_debug.last_instance = instance;
  tuh_vid_pid_get(dev_addr, &usb_input_debug.last_vid,
                  &usb_input_debug.last_pid);
  drop_hid_interfaces_beside_xbox(dev_addr);

  int slot = find_device_by_addr(dev_addr, instance);
  if (slot >= 0) {
    clear_usb_device_slot(static_cast<uint8_t>(slot));
    usb_input_debug.mount_replace_count++;
  } else {
    slot = slot_for_new_device(dev_addr);
  }
  if (slot < 0) {
    return;
  }

  UsbDeviceReportWrite write(static_cast<uint8_t>(slot));
  usb_devices[slot].dev_addr = dev_addr;
  usb_devices[slot].instance = instance;
  usb_devices[slot].vid = usb_input_debug.last_vid;
  usb_devices[slot].pid = usb_input_debug.last_pid;
  usb_devices[slot].bcd_device = inputusb_device_bcd(dev_addr);
  set_device_topology(slot, dev_addr, instance);
  if (subtype == kXusbSubtypeWheel) {
    usb_devices[slot].display_identity = USB_DISPLAY_IDENTITY_XINPUT_WHEEL;
  }
  usb_devices[slot].report.CONFIG.DEVICE_TYPE = DEVICE_TYPE_XINPUT;
  usb_devices[slot].report.CONFIG.HAS_ANALOG_TRIGGERS = 1;
  usb_devices[slot].report.CONFIG.HAS_BTN_HOME = 1;
  usb_devices[slot].connected = false;
  clear_xusb_slot_runtime(slot);
  clear_ps4_slot_runtime(slot);
  xusb_init_phase[slot] = 1;
  (void)subtype;
}

void inputusb_xgip_umount_cb(uint8_t dev_addr, uint8_t instance) {
  usb_input_debug.xgip_umount_count++;
  usb_input_debug.last_dev_addr = dev_addr;
  usb_input_debug.last_instance = instance;
  const int slot = find_device_by_addr(dev_addr, instance);
  if (slot < 0) {
    return;
  }
  clear_usb_device_slot(static_cast<uint8_t>(slot));
}

void inputusb_xgip_rumble_complete_cb(uint8_t dev_addr, uint8_t instance,
                                     bool success) {
  if (success) return;
  const int slot = find_device_by_addr(dev_addr, instance);
  if (slot >= 0 &&
      usb_devices[slot].report.CONFIG.DEVICE_TYPE == DEVICE_TYPE_XINPUT) {
    xusb_rumble_dirty[slot] = true;
  }
}

void inputusb_xgip_report_received_cb(uint8_t dev_addr, uint8_t instance,
                                     uint8_t const* report, uint16_t len) {
  usb_input_debug.xgip_report_count++;
  usb_input_debug.report_count++;
  usb_input_debug.last_dev_addr = dev_addr;
  usb_input_debug.last_instance = instance;
  usb_input_debug.last_report_len =
      (len > 255) ? 255 : static_cast<uint8_t>(len);
  memset(usb_input_debug.last_report_head, 0,
         sizeof(usb_input_debug.last_report_head));
  if (report != nullptr && len > 0) {
    const uint16_t copyLen =
        min(len, static_cast<uint16_t>(sizeof(usb_input_debug.last_report_head)));
    memcpy(usb_input_debug.last_report_head, report, copyLen);
  }

  const int slot = find_device_by_addr(dev_addr, instance);
  if (slot < 0) {
    return;
  }

  UsbLatencyDecodeScope latencyDecode(
      static_cast<uint8_t>(slot), USB_LATENCY_INPUT_NATIVE);
  record_input_report_timing(static_cast<uint8_t>(slot));

  // Guide comes in its own virtual-key packets and stays down until its
  // release packet; a disconnect clears the whole slot.
  usb_input_report_t staged = usb_devices[slot].report;
  if (inputusb_merge_xgip_report(report, len, usb_devices[slot].vid,
                                 usb_devices[slot].pid, &staged)) {
    publish_device_report(static_cast<uint8_t>(slot), staged);
    mark_device_connected(slot);
  }
}

void inputusb_xid_mount_cb(uint8_t dev_addr, uint8_t instance) {
  usb_input_debug.xusb_mount_count++;
  usb_input_debug.last_dev_addr = dev_addr;
  usb_input_debug.last_instance = instance;
  tuh_vid_pid_get(dev_addr, &usb_input_debug.last_vid,
                  &usb_input_debug.last_pid);

  int slot = find_device_by_addr(dev_addr, instance);
  if (slot >= 0) {
    clear_usb_device_slot(static_cast<uint8_t>(slot));
    usb_input_debug.mount_replace_count++;
  } else {
    slot = slot_for_new_device(dev_addr);
  }
  if (slot < 0) return;

  UsbDeviceReportWrite write(static_cast<uint8_t>(slot));
  usb_devices[slot].dev_addr = dev_addr;
  usb_devices[slot].instance = instance;
  usb_devices[slot].vid = usb_input_debug.last_vid;
  usb_devices[slot].pid = usb_input_debug.last_pid;
  usb_devices[slot].bcd_device = inputusb_device_bcd(dev_addr);
  set_device_topology(slot, dev_addr, instance);
  usb_devices[slot].report.CONFIG.DEVICE_TYPE = DEVICE_TYPE_XID;
  usb_devices[slot].report.CONFIG.HAS_ANALOG_TRIGGERS = 1;
  usb_devices[slot].report.CONFIG.HAS_ANALOG_MAIN_BUTTONS = 1;
  usb_devices[slot].connected = false;
  clear_xusb_slot_runtime(slot);
  clear_ps4_slot_runtime(slot);
  xusb_init_phase[slot] = 0;
}

void inputusb_xid_umount_cb(uint8_t dev_addr, uint8_t instance) {
  inputusb_xusb_umount_cb(dev_addr, instance);
}

void inputusb_xid_report_received_cb(uint8_t dev_addr, uint8_t instance,
                                    uint8_t const* report, uint16_t len) {
  usb_input_debug.xusb_report_count++;
  usb_input_debug.report_count++;
  usb_input_debug.last_dev_addr = dev_addr;
  usb_input_debug.last_instance = instance;
  usb_input_debug.last_report_len =
      len > 255 ? 255 : static_cast<uint8_t>(len);
  memset(usb_input_debug.last_report_head, 0,
         sizeof(usb_input_debug.last_report_head));
  if (report != nullptr && len != 0) {
    const uint16_t copyLen =
        min(len, static_cast<uint16_t>(
                     sizeof(usb_input_debug.last_report_head)));
    memcpy(usb_input_debug.last_report_head, report, copyLen);
  }

  const int slot = find_device_by_addr(dev_addr, instance);
  if (slot < 0) return;
  UsbLatencyDecodeScope latencyDecode(
      static_cast<uint8_t>(slot), USB_LATENCY_INPUT_NATIVE);
  record_input_report_timing(static_cast<uint8_t>(slot));
  usb_input_report_t parsed = {};
  if (inputusb_decode_xid_input_report(report, len, &parsed)) {
    publish_device_report(static_cast<uint8_t>(slot), parsed);
    mark_device_connected(slot);
  }
}

void tuh_bluetoothusb_hid_mount_cb(uint8_t dev_addr,
                                   uint8_t idx,
                                   const BluetoothUsbHidDeviceData* device_data) {
  const int slot = ensure_bluetooth_hid_device(dev_addr, idx, device_data);
  if (slot < 0) {
    return;
  }
  usb_input_debug.hid_mount_count++;
  usb_input_debug.last_dev_addr = usb_devices[slot].dev_addr;
  usb_input_debug.last_instance = usb_devices[slot].instance;
  usb_input_debug.last_vid = usb_devices[slot].vid;
  usb_input_debug.last_pid = usb_devices[slot].pid;
}

void tuh_bluetoothusb_hid_umount_cb(uint8_t dev_addr, uint8_t idx) {
  if (bluetooth_hid_slot < 0 || bluetooth_hid_slot >= MAX_USB_DEVICES) {
    bluetooth_controller_type_hint = BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
    return;
  }
  if (usb_devices[bluetooth_hid_slot].dev_addr != dev_addr ||
      usb_devices[bluetooth_hid_slot].instance != idx) {
    bluetooth_controller_type_hint = BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
    return;
  }
  clear_bluetooth_hid_device_slot(bluetooth_hid_slot);
  usb_input_debug.hid_umount_count++;
}

void tuh_bluetoothusb_hid_report_received_cb(uint8_t dev_addr,
                                             uint8_t idx,
                                             uint8_t const* report,
                                             uint16_t len,
                                             const BluetoothUsbHidDeviceData* device_data) {
  if (report == nullptr || len < 3 || report[0] != 0xA1) {
    return;
  }

  const int slot = ensure_bluetooth_hid_device(dev_addr, idx, device_data);
  if (slot < 0) {
    return;
  }
  bluetooth_hid_last_report_ms = millis();

  usb_input_debug.report_count++;
  usb_input_debug.last_dev_addr = usb_devices[slot].dev_addr;
  usb_input_debug.last_instance = usb_devices[slot].instance;
  usb_input_debug.last_report_len = (len > 255) ? 255 : (uint8_t)len;
  memset(usb_input_debug.last_report_head, 0, sizeof(usb_input_debug.last_report_head));
  const uint16_t copyLen = (len < sizeof(usb_input_debug.last_report_head))
      ? len
      : sizeof(usb_input_debug.last_report_head);
  memcpy(usb_input_debug.last_report_head, report, copyLen);

  const uint8_t* hidReport = &report[1];
  const uint16_t hidReportLen = static_cast<uint16_t>(len - 1);

  usb_input_report_t parsed = {};
  const bool dualShock3Hint = bluetooth_controller_type_hint == BLUETOOTH_CONTROLLER_TYPE_DUALSHOCK3;
  const bool dualSenseHint = bluetooth_controller_type_hint == BLUETOOTH_CONTROLLER_TYPE_DUALSENSE;
  const bool wiimoteHint = bluetooth_controller_type_hint == BLUETOOTH_CONTROLLER_TYPE_WII;
  if (is_8bitdo_bluetooth_device(device_data)) {
    parse_8bitdo_ble_report(hidReport, hidReportLen, &parsed);
  }
  if (dualShock3Hint) {
    parse_ps3_report(hidReport, hidReportLen, &parsed);
  }
  if (parsed.CONFIG.DEVICE_TYPE == DEVICE_TYPE_NONE && wiimoteHint) {
    parse_wiimote_core_report(hidReport, hidReportLen, &parsed);
  }
  if (parsed.CONFIG.DEVICE_TYPE == DEVICE_TYPE_NONE &&
      (hidReport[0] == 0x30 || hidReport[0] == 0x3F)) {
    parse_switch_bt_compact_report(hidReport, hidReportLen, &parsed);
    if (parsed.CONFIG.DEVICE_TYPE == DEVICE_TYPE_NONE) {
      parse_switch_pro_report(
          hidReport, hidReportLen, switchProDefaultStickCalibration(), &parsed);
    }
  }
  if (parsed.CONFIG.DEVICE_TYPE == DEVICE_TYPE_NONE) {
    parse_ps5_bluetooth_report(hidReport, hidReportLen, &parsed);
  }
  if (parsed.CONFIG.DEVICE_TYPE == DEVICE_TYPE_NONE &&
      hidReportLen >= 49 &&
      hidReportLen <= 51 &&
      hidReport[0] == 0x01 &&
      !dualSenseHint) {
    parse_ps3_report(hidReport, hidReportLen, &parsed);
  }
  const bool dualShock4Hint = bluetooth_controller_type_hint == BLUETOOTH_CONTROLLER_TYPE_DUALSHOCK4;
  if (parsed.CONFIG.DEVICE_TYPE == DEVICE_TYPE_NONE &&
      (dualShock4Hint ||
       hidReport[0] == 0x11 ||
       hidReport[0] == 0x12 ||
       hidReport[0] == 0x13 ||
       hidReport[0] == 0x14 ||
       hidReport[0] == 0x15 ||
       hidReport[0] == 0x16 ||
       hidReport[0] == 0x17 ||
       hidReport[0] == 0x18 ||
       hidReport[0] == 0x19)) {
    parse_ps4_bluetooth_report(hidReport, hidReportLen, &parsed);
    if (dualSenseHint &&
        parsed.CONFIG.DEVICE_TYPE == DEVICE_TYPE_PS4) {
      parsed.CONFIG.DEVICE_TYPE = DEVICE_TYPE_PS5;
      parsed.CONFIG.HAS_BTN_HOME = 1;
    }
  }
  if (parsed.CONFIG.DEVICE_TYPE == DEVICE_TYPE_NONE) {
    parse_compact_ps_style_bluetooth_report(hidReport, hidReportLen, &parsed);
  }
  if (parsed.CONFIG.DEVICE_TYPE == DEVICE_TYPE_NONE) {
    parse_legacy_generic_hid_report(hidReport, hidReportLen, &parsed, true);
  }
  if (parsed.CONFIG.DEVICE_TYPE != DEVICE_TYPE_NONE) {
    if (parsed.CONFIG.DEVICE_TYPE == DEVICE_TYPE_PS4 ||
        parsed.CONFIG.DEVICE_TYPE == DEVICE_TYPE_PS5) {
      parsed.CONFIG.HAS_BTN_HOME = 1;
    }
    publish_device_report(static_cast<uint8_t>(slot), parsed);
    mark_device_connected(slot);
  }
}

// XInput callbacks
void inputusb_xinput_mount_cb(uint8_t dev_addr, uint8_t instance, const xinputh_interface_t *xinput_itf) {
  int slot = find_device_by_addr(dev_addr, instance);
  if (slot >= 0) {
    clear_usb_device_slot(static_cast<uint8_t>(slot));
    usb_input_debug.mount_replace_count++;
  } else {
    slot = slot_for_new_device(dev_addr);
  }
  if (slot < 0) return;

  uint16_t vid, pid;
  tuh_vid_pid_get(dev_addr, &vid, &pid);

  UsbDeviceReportWrite write(static_cast<uint8_t>(slot));
  mark_device_connected(slot);
  usb_devices[slot].dev_addr = dev_addr;
  usb_devices[slot].instance = instance;
  usb_devices[slot].bluetooth_controller_type = BLUETOOTH_CONTROLLER_TYPE_UNKNOWN;
  usb_devices[slot].vid = vid;
  usb_devices[slot].pid = pid;
  set_device_topology(slot, dev_addr, instance);
  usb_devices[slot].report.CONFIG.DEVICE_TYPE = DEVICE_TYPE_XINPUT;
  usb_devices[slot].report.CONFIG.HAS_ANALOG_TRIGGERS = 1;
  usb_devices[slot].report.CONFIG.HAS_BTN_HOME = 1;

  (void)xinput_itf;
}

void inputusb_xinput_umount_cb(uint8_t dev_addr, uint8_t instance) {
  int slot = find_device_by_addr(dev_addr, instance);
  if (slot >= 0) {
    clear_usb_device_slot(static_cast<uint8_t>(slot));
  }
}

void inputusb_xinput_report_received_cb(uint8_t dev_addr, uint8_t instance, xinputh_interface_t const* xid_itf, uint16_t len) {
  // This firmware tree does not currently include an XInput host class with a
  // concrete xinputh_interface_t definition. HID controllers are handled above;
  // native USB XInput controllers need a dedicated host driver import/port.
  (void)dev_addr;
  (void)instance;
  (void)xid_itf;
  (void)len;
}

// Stub callbacks for unsupported types
void inputusb_densha_mount_cb(uint8_t dev_addr, uint8_t instance, const denshah_interface_t *densha_itf) {
  (void)dev_addr; (void)instance; (void)densha_itf;
}
void inputusb_densha_umount_cb(uint8_t dev_addr, uint8_t instance) {
  (void)dev_addr; (void)instance;
}
void inputusb_densha_report_received_cb(uint8_t dev_addr, uint8_t instance, uint8_t const* report, uint16_t len) {
  (void)dev_addr; (void)instance; (void)report; (void)len;
}
void inputusb_horifs2_mount_cb(uint8_t dev_addr, uint8_t instance, const horifs2h_interface_t *horifs2_itf) {
  (void)dev_addr; (void)instance; (void)horifs2_itf;
}
void inputusb_horifs2_umount_cb(uint8_t dev_addr, uint8_t instance) {
  (void)dev_addr; (void)instance;
}
void inputusb_horifs2_report_received_cb(uint8_t dev_addr, uint8_t instance, uint8_t const* report, uint16_t len) {
  (void)dev_addr; (void)instance; (void)report; (void)len;
}

#else // !ENABLE_INPUT_USB

// Stub implementations when disabled
void input_usb_setup(void) {
  usb_host_service_request_start();
}
void input_usb_loop(void) {
  // PIO-USB host tasking runs on core1.
}
void inputusb_scan_mounted_devices(void) {}
void input_usb_set_rumble(uint8_t device_index, uint8_t left, uint8_t right) {
  (void)device_index; (void)left; (void)right;
}
void input_usb_set_logical_player_for_device(uint8_t device_index,
                                             uint8_t logical_player) {
  (void)device_index;
  (void)logical_player;
}
bool inputusb_queue_ds3_pairing(const uint8_t host_address[6]) {
  (void)host_address;
  return false;
}
bool inputusb_has_wired_ds3() {
  return false;
}
bool inputusb_ds3_pairing_verified(const uint8_t host_address[6]) {
  (void)host_address;
  return false;
}
usb_input_device_t* get_usb_device(uint8_t device_index) {
  static usb_input_device_t dummy = {0};
  (void)device_index;
  return &dummy;
}
const char* inputusb_device_display_name(uint8_t device_index) {
  (void)device_index;
  return nullptr;
}
bool inputusb_device_identity(uint8_t device_index,
                              usb_input_device_identity_t* identity) {
  (void)device_index;
  if (identity != nullptr) memset(identity, 0, sizeof(*identity));
  return false;
}
bool inputusb_device_button_state(uint8_t device_index, uint32_t* buttons) {
  (void)device_index;
  if (buttons != nullptr) *buttons = 0;
  return false;
}

bool inputusb_copy_device_report(uint8_t device_index,
                                 usb_input_report_t* report,
                                 uint32_t* mapping_revision) {
  (void)device_index; (void)report; (void)mapping_revision;
  return false;
}

uint8_t get_usb_device_count(void) {
  return 0;
}
usb_input_debug_status_t inputusb_debug_status(void) {
  usb_input_debug_status_t status = {};
  return status;
}
void inputusb_report_rate_reset(void) {}
void inputusb_report_rate_stop(void) {}
bool inputusb_report_rate_snapshot(uint8_t device_index,
                                   usb_input_report_rate_t* snapshot) {
  (void)device_index;
  if (snapshot != nullptr) memset(snapshot, 0, sizeof(*snapshot));
  return false;
}
int32_t inputusb_convertAnalogPrecision(usb_analog_axis_t axis, uint8_t target_precision) {
  (void)target_precision;
  return axis.value;
}
void inputusb_device_mount_cb(uint8_t daddr) { (void)daddr; }
void inputusb_device_umount_cb(uint8_t daddr) { (void)daddr; }
void inputusb_hid_mount_cb(uint8_t dev_addr, uint8_t idx, uint8_t const* report_desc, uint16_t desc_len) {
  (void)dev_addr; (void)idx; (void)report_desc; (void)desc_len;
}
void inputusb_hid_umount_cb(uint8_t dev_addr, uint8_t idx) { (void)dev_addr; (void)idx; }
void inputusb_hid_report_received_cb(uint8_t dev_addr, uint8_t idx, uint8_t const* report, uint16_t len) {
  (void)dev_addr; (void)idx; (void)report; (void)len;
}
void inputusb_hid_get_report_response(uint8_t dev_addr, uint8_t idx,
                                      uint8_t report_id,
                                      uint8_t const* report, uint16_t len) {
  (void)dev_addr; (void)idx; (void)report_id; (void)report; (void)len;
}
void inputusb_xusb_mount_cb(uint8_t dev_addr, uint8_t instance, uint8_t subtype) {
  (void)dev_addr; (void)instance; (void)subtype;
}
void inputusb_xusb_umount_cb(uint8_t dev_addr, uint8_t instance) {
  (void)dev_addr; (void)instance;
}
void inputusb_xusb_report_received_cb(uint8_t dev_addr, uint8_t instance,
                                     uint8_t const* report, uint16_t len) {
  (void)dev_addr; (void)instance; (void)report; (void)len;
}
void inputusb_xusb_wireless_report_received_cb(
    uint8_t dev_addr, uint8_t instance, uint8_t const* report, uint16_t len) {
  (void)dev_addr; (void)instance; (void)report; (void)len;
}
void inputusb_xgip_mount_cb(uint8_t dev_addr, uint8_t instance, uint8_t subtype) {
  (void)dev_addr; (void)instance; (void)subtype;
}
void inputusb_xgip_umount_cb(uint8_t dev_addr, uint8_t instance) {
  (void)dev_addr; (void)instance;
}
void inputusb_xgip_rumble_complete_cb(uint8_t dev_addr, uint8_t instance,
                                     bool success) {
  (void)dev_addr; (void)instance; (void)success;
}
void inputusb_xgip_report_received_cb(uint8_t dev_addr, uint8_t instance,
                                     uint8_t const* report, uint16_t len) {
  (void)dev_addr; (void)instance; (void)report; (void)len;
}
void inputusb_xid_mount_cb(uint8_t dev_addr, uint8_t instance) {
  (void)dev_addr; (void)instance;
}
void inputusb_xid_umount_cb(uint8_t dev_addr, uint8_t instance) {
  (void)dev_addr; (void)instance;
}
void inputusb_xid_report_received_cb(uint8_t dev_addr, uint8_t instance,
                                    uint8_t const* report, uint16_t len) {
  (void)dev_addr; (void)instance; (void)report; (void)len;
}
void inputusb_xinput_mount_cb(uint8_t dev_addr, uint8_t instance, const xinputh_interface_t *xinput_itf) {
  (void)dev_addr; (void)instance; (void)xinput_itf;
}
void inputusb_xinput_umount_cb(uint8_t dev_addr, uint8_t instance) { (void)dev_addr; (void)instance; }
void inputusb_xinput_report_received_cb(uint8_t dev_addr, uint8_t instance, xinputh_interface_t const* xid_itf, uint16_t len) {
  (void)dev_addr; (void)instance; (void)xid_itf; (void)len;
}
void inputusb_densha_mount_cb(uint8_t dev_addr, uint8_t instance, const denshah_interface_t *densha_itf) {
  (void)dev_addr; (void)instance; (void)densha_itf;
}
void inputusb_densha_umount_cb(uint8_t dev_addr, uint8_t instance) { (void)dev_addr; (void)instance; }
void inputusb_densha_report_received_cb(uint8_t dev_addr, uint8_t instance, uint8_t const* report, uint16_t len) {
  (void)dev_addr; (void)instance; (void)report; (void)len;
}
void inputusb_horifs2_mount_cb(uint8_t dev_addr, uint8_t instance, const horifs2h_interface_t *horifs2_itf) {
  (void)dev_addr; (void)instance; (void)horifs2_itf;
}
void inputusb_horifs2_umount_cb(uint8_t dev_addr, uint8_t instance) { (void)dev_addr; (void)instance; }
void inputusb_horifs2_report_received_cb(uint8_t dev_addr, uint8_t instance, uint8_t const* report, uint16_t len) {
  (void)dev_addr; (void)instance; (void)report; (void)len;
}
void inputusb_write_device_debug(Print& out) { (void)out; }

#endif // ENABLE_INPUT_USB
