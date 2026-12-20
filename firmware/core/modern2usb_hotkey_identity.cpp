#include "../product_config.h"
#include "modern2usb_hotkey_profiles.h"
#include "modern2usb_hotkey_capabilities.h"
#include <string.h>

#if defined(ADAPT_CAP_CONTROLLER_HOTKEY_PROFILES)
#include "../input/usb_bt_composite/Input_UsbBt.h"
#include "../input/usb_bt_composite/usb_bt_identity.h"
#include "../input/usb_host/input_usb/input_usb.h"
#include "../input/usb_host/usb_xinput_host.h"
#ifdef ENABLE_INPUT_ESP32_SPI
#include "../input/esp32_spi/Input_Esp32Spi.h"
#include "../input/esp32_spi/esp32_spi_protocol.h"
#endif

namespace {
using modern_hotkey::Capabilities;
using modern_hotkey::Family;
uint32_t appendHash(uint32_t value, const void* bytes, size_t count) {
  const auto* data = static_cast<const uint8_t*>(bytes);
  for (size_t i = 0; i < count; ++i) { value ^= data[i]; value *= 16777619u; }
  return value;
}

Family usbFamily(const usb_input_device_t& d, uint8_t nativeProtocol) {
  switch (d.report.CONFIG.DEVICE_TYPE) {
    case DEVICE_TYPE_PS3: return Family::Ps3;
    case DEVICE_TYPE_PS4: return Family::Ps4;
    case DEVICE_TYPE_PS5: return Family::Ps5;
    case DEVICE_TYPE_XID: return Family::XboxClassic;
    case DEVICE_TYPE_XINPUT:
      return nativeProtocol == USB_XINPUT_HOST_XBOXONE ||
             nativeProtocol == USB_XINPUT_HOST_XBOX_WIRELESS_ADAPTER
          ? Family::XboxOne : Family::Xbox360;
    case DEVICE_TYPE_SWITCH:
      if (d.vid == 0x057E && (d.pid == 0x2017 || d.pid == 0x2019 || d.pid == 0x201E))
        return Family::Nso;
      return Family::Switch;
    default: return Family::Unknown;
  }
}

Capabilities genericCapabilities(uint8_t source, const HidMappingProfile& profile) {
  Capabilities caps{modern_hotkey::basic | modern_hotkey::extras, 0};
  constexpr uint8_t slots[] = {8, 9, 10, 12, 13};
  constexpr uint32_t bits[] = {INPUT_L3, INPUT_R3, INPUT_START, INPUT_HOME, INPUT_CAPTURE};
  for (uint8_t i = 0; i < 5; ++i)
    if (profile.button_source[slots[i]] != HID_MAPPING_SOURCE_NONE) caps.present |= bits[i];
  usb_hid_learning_snapshot_t snapshot{};
  const bool haveSnapshot = inputusb_generic_learning_snapshot(source, &snapshot);
  constexpr uint32_t directions[] = {INPUT_PAD_U, INPUT_PAD_D, INPUT_PAD_L, INPUT_PAD_R};
  for (uint8_t i = 0; i < 4; ++i) {
    bool mapped = false;
    if (profile.flags & HID_MAPPING_PROFILE_AXIS_DPAD)
      mapped = hidMappingProfileAxisDpadSource(profile, i) != HID_MAPPING_SOURCE_NONE;
    else if (profile.flags & HID_MAPPING_PROFILE_BUTTON_DPAD)
      mapped = hidMappingProfileButtonDpadSource(profile, i) != HID_MAPPING_SOURCE_NONE;
    else if (haveSnapshot)
      mapped = (profile.hat_source != HID_MAPPING_SOURCE_NONE && snapshot.descriptor_has_hat) ||
               (snapshot.descriptor_dpad_mask & (1u << i));
    if (mapped) caps.present |= directions[i];
  }
  return caps;
}

bool usbIdentity(uint8_t source, Modern2UsbHotkeyProfileKey& key, uint32_t* token,
                 uint32_t* known, uint32_t* present) {
  const auto* device = get_usb_device(source);
  if (!device || !device->connected || !device->connection_order) return false;
  key = {};
  key.vid = device->vid;
  key.pid = device->pid;
  key.transport = MODERN2USB_HOTKEY_TRANSPORT_USB;
  key.protocol = device->report.CONFIG.DEVICE_TYPE;
  const auto nativeProtocol = static_cast<uint8_t>(
      usb_xinput_host_type(device->dev_addr, device->instance));
  uint32_t fingerprint = appendHash(2166136261u, &device->bcd_device, sizeof(device->bcd_device));
  fingerprint = appendHash(fingerprint, &key.protocol, sizeof(key.protocol));
  fingerprint = appendHash(fingerprint, &nativeProtocol, sizeof(nativeProtocol));
  usb_hid_mapping_target_t target{};
  if (inputusb_generic_capture_mapping(source, &target)) {
    fingerprint = appendHash(fingerprint, &target.key.descriptor_crc32, sizeof(target.key.descriptor_crc32));
    fingerprint = appendHash(fingerprint, &target.key.identity_crc16, sizeof(target.key.identity_crc16));
    key.report_id = target.key.report_id;
    // target.interface_number is TinyUSB's transient instance, not a stable
    // descriptor interface. Descriptor + report ID identify the personality.
  }
  key.report_fingerprint = appendHash(fingerprint, &key.report_id, sizeof(key.report_id));
  if (device->identity_valid && usbBtIdentityAddressValid(device->identity_addr))
    memcpy(key.identity, device->identity_addr, sizeof(key.identity));
  if (token) {
    uint32_t connection = appendHash(2166136261u, &device->connection_order, sizeof(device->connection_order));
    connection = appendHash(connection, &source, sizeof(source));
    *token = connection ? connection : 1;
  }
  if (known || present) {
    HidMappingProfile profile{};
    Capabilities caps = inputusb_generic_copy_active_mapping(source, &profile)
        ? genericCapabilities(source, profile)
        : modern_hotkey::nativeCapabilities(usbFamily(*device, nativeProtocol));
    if (known) *known = caps.known;
    if (present) *present = caps.present;
  }
  return true;
}

#ifdef ENABLE_INPUT_ESP32_SPI
Family bluetoothFamily(uint8_t type) {
  switch (type) {
    case ESP32_SPI_CONTROLLER_DUALSHOCK3: return Family::Ps3;
    case ESP32_SPI_CONTROLLER_DUALSHOCK4: return Family::Ps4;
    case ESP32_SPI_CONTROLLER_DUALSENSE: return Family::Ps5;
    case ESP32_SPI_CONTROLLER_SWITCH:
    case ESP32_SPI_CONTROLLER_SWITCH2: return Family::Switch;
    case ESP32_SPI_CONTROLLER_SWITCH_N64:
    case ESP32_SPI_CONTROLLER_SWITCH_NES:
    case ESP32_SPI_CONTROLLER_SWITCH_SNES:
    case ESP32_SPI_CONTROLLER_SWITCH_GENESIS: return Family::Nso;
    case ESP32_SPI_CONTROLLER_XBOX: return Family::XboxOne;
    case ESP32_SPI_CONTROLLER_WII: return Family::Wii;
    case ESP32_SPI_CONTROLLER_WII_U_PRO: return Family::WiiU;
    // Single Joy-Con and generic BT layouts are not guaranteed full pads.
    default: return Family::Unknown;
  }
}
bool bluetoothIdentity(uint8_t source, Modern2UsbHotkeyProfileKey& key, uint32_t* token,
                       uint32_t* known, uint32_t* present) {
  const auto status = esp32SpiRuntimeStatus();
  if (source >= ESP32_SPI_BRIDGE_MAX_PLAYERS || !(status.connected_mask & (1u << source)) ||
      !usbBtIdentityAddressValid(status.identity_addr[source])) return false;
  key = {};
  key.transport = MODERN2USB_HOTKEY_TRANSPORT_BLUETOOTH;
  key.protocol = status.controller_type[source];
  memcpy(key.identity, status.identity_addr[source], sizeof(key.identity));
  key.report_fingerprint = appendHash(2166136261u, &key.protocol, sizeof(key.protocol));
  if (token) {
    uint32_t connection = appendHash(key.report_fingerprint, key.identity, sizeof(key.identity));
    connection = appendHash(connection, &source, sizeof(source));
    *token = connection ? connection : 1;
  }
  const auto caps = modern_hotkey::nativeCapabilities(bluetoothFamily(key.protocol));
  if (known) *known = caps.known;
  if (present) *present = caps.present;
  return true;
}
#endif

bool resolveIdentity(uint8_t logical, Modern2UsbHotkeyProfileKey& key, uint32_t* token,
                     uint32_t* known, uint32_t* present) {
#ifdef ENABLE_INPUT_USB_BT
  const auto owner = usbBtLogicalPlayerOwner(logical);
  if (owner.source == USB_BT_INPUT_USB)
    return usbIdentity(owner.source_slot, key, token, known, present);
#ifdef ENABLE_INPUT_ESP32_SPI
  if (owner.source == USB_BT_INPUT_BLUETOOTH)
    return bluetoothIdentity(owner.source_slot, key, token, known, present);
#endif
  return false; // Never reinterpret an unowned logical player as a physical slot.
#else
  return usbIdentity(logical, key, token, known, present);
#endif
}
} // namespace

bool modern2usbHotkeyKeyForController(uint8_t logical, Modern2UsbHotkeyProfileKey& key) {
  return resolveIdentity(logical, key, nullptr, nullptr, nullptr);
}
bool modern2usbHotkeyControllerCapabilities(uint8_t logical, uint32_t& known,
                                           uint32_t& present, uint32_t& token) {
  known = present = token = 0;
  Modern2UsbHotkeyProfileKey key{};
  return resolveIdentity(logical, key, &token, &known, &present);
}
#else
bool modern2usbHotkeyKeyForController(uint8_t, Modern2UsbHotkeyProfileKey&) { return false; }
bool modern2usbHotkeyControllerCapabilities(uint8_t, uint32_t& known, uint32_t& present, uint32_t& token) {
  known = present = token = 0;
  return false;
}
#endif
