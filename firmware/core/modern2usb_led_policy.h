#pragma once

#include <stdint.h>

enum Modern2UsbHostFamily : uint8_t {
  MODERN2USB_HOST_NONE = 0,
  MODERN2USB_HOST_NINTENDO,
  MODERN2USB_HOST_MICROSOFT,
  MODERN2USB_HOST_SONY,
  MODERN2USB_HOST_DINPUT,
};

struct Modern2UsbLedColor {
  uint8_t r;
  uint8_t g;
  uint8_t b;
};

Modern2UsbHostFamily modern2usbHostFamilyFromOutputMode(uint8_t output_mode);
Modern2UsbLedColor modern2usbColorForHostFamily(Modern2UsbHostFamily family);
uint8_t modern2usbPairingPulseLevel(uint32_t now_ms);
uint8_t modern2usbFirmwareUpdatePulseLevel(uint32_t now_ms);
uint8_t modern2usbAuthPulseLevel(uint32_t now_ms);
