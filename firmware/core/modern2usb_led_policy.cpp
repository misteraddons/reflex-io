#include "modern2usb_led_policy.h"

#include "../output/output_mode.h"

Modern2UsbHostFamily modern2usbHostFamilyFromOutputMode(uint8_t outputMode) {
  switch (static_cast<outputMode_t>(outputMode)) {
    case OUTPUT_SWITCH:
    case OUTPUT_SWITCHPRO:
    case OUTPUT_SWITCH2PRO:
    case OUTPUT_GCWIIU:
      return MODERN2USB_HOST_NINTENDO;

    case OUTPUT_XINPUT:
    case OUTPUT_XID:
    case OUTPUT_XINPUTW:
    case OUTPUT_XINPUT2P:
    case OUTPUT_XBOXONE:
      return MODERN2USB_HOST_MICROSOFT;

    case OUTPUT_PS3:
    case OUTPUT_PS4:
    case OUTPUT_PS5:
      return MODERN2USB_HOST_SONY;

    case OUTPUT_AUTO:
    case OUTPUT_LAST:
      return MODERN2USB_HOST_NONE;

    case OUTPUT_HID:
    case OUTPUT_MISTER:
    case OUTPUT_MISTER_JOGCON:
    case OUTPUT_MISTER_NEGCON:
    case OUTPUT_MISTER_GUNCON:
    case OUTPUT_RESERVED_JOGCON:
    case OUTPUT_RESERVED_MOUSE:
    case OUTPUT_PANTHERLORD:
    case OUTPUT_MDMINI:
    case OUTPUT_KEYBOARD:
    default:
      return MODERN2USB_HOST_DINPUT;
  }
}

Modern2UsbLedColor modern2usbColorForHostFamily(Modern2UsbHostFamily family) {
  switch (family) {
    case MODERN2USB_HOST_NINTENDO: return {255, 0, 0};
    case MODERN2USB_HOST_MICROSOFT: return {0, 255, 0};
    case MODERN2USB_HOST_SONY: return {0, 0, 255};
    case MODERN2USB_HOST_DINPUT: return {255, 255, 255};
    case MODERN2USB_HOST_NONE:
    default: return {0, 0, 0};
  }
}

uint8_t modern2usbPairingPulseLevel(uint32_t nowMs) {
  // 1.5 second triangular breath. Keep a dim blue floor so pairing remains
  // visible at the low point without an abrupt on/off blink.
  constexpr uint16_t kPeriodMs = 1500;
  constexpr uint8_t kMinimum = 24;
  const uint16_t phase = static_cast<uint16_t>(nowMs % kPeriodMs);
  const uint16_t rising = phase < kPeriodMs / 2
      ? phase
      : static_cast<uint16_t>(kPeriodMs - phase);
  const uint16_t range = 255u - kMinimum;
  return static_cast<uint8_t>(
      kMinimum + (static_cast<uint32_t>(rising) * range * 2u) / kPeriodMs);
}

uint8_t modern2usbFirmwareUpdatePulseLevel(uint32_t nowMs) {
  // Four-second triangular breath. The status color is white and the device
  // brightness setting supplies the final output limit (64 by default).
  constexpr uint16_t kPeriodMs = 4000;
  constexpr uint8_t kMinimum = 32;
  const uint16_t phase = static_cast<uint16_t>(nowMs % kPeriodMs);
  const uint16_t rising = phase < kPeriodMs / 2
      ? phase
      : static_cast<uint16_t>(kPeriodMs - phase);
  const uint16_t range = 255u - kMinimum;
  return static_cast<uint8_t>(
      kMinimum + (static_cast<uint32_t>(rising) * range * 2u) / kPeriodMs);
}

uint8_t modern2usbAuthPulseLevel(uint32_t nowMs) {
  // Two-second triangular breath while a console is waiting for an auth
  // provider. The caller supplies the host-family color. Keep a visible floor
  // so "locked" cannot look like "off".
  constexpr uint16_t kPeriodMs = 2000;
  constexpr uint8_t kMinimum = 24;
  const uint16_t phase = static_cast<uint16_t>(nowMs % kPeriodMs);
  const uint16_t rising = phase < kPeriodMs / 2
      ? phase
      : static_cast<uint16_t>(kPeriodMs - phase);
  const uint16_t range = 255u - kMinimum;
  return static_cast<uint8_t>(
      kMinimum + (static_cast<uint32_t>(rising) * range * 2u) / kPeriodMs);
}
