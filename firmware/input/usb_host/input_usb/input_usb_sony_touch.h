#pragma once

#include <stdint.h>

#include "../../../core/touch_contact.h"

// Official wired DualShock 4 and DualSense input reports are numbered 0x01.
// Keep framing independent of descriptor availability so a descriptorless
// recovery mount cannot shift LX into the report-ID byte and, more
// importantly, shift every touch offset by one.
inline bool sonyUsbNumberedInputBody(
    const uint8_t* report,
    uint16_t length,
    const uint8_t*& body,
    uint16_t& bodyLength) {
  body = nullptr;
  bodyLength = 0;
  if (report == nullptr || length <= 1u || report[0] != 0x01u) {
    return false;
  }
  body = report + 1u;
  bodyLength = static_cast<uint16_t>(length - 1u);
  return true;
}

inline bool decodeDualShock4UsbTouch(
    const uint8_t* body,
    uint16_t length,
    ControllerTouchContact output[2]) {
  if (output == nullptr) return false;
  output[0] = {};
  output[1] = {};
  if (body == nullptr || length < 42u) return false;

  const uint16_t availableReports =
      static_cast<uint16_t>((length - 33u) / 9u);
  const uint8_t reportCount = body[32];
  if (reportCount == 0u) return true;
  if (reportCount > availableReports) return false;

  const uint16_t latest =
      static_cast<uint16_t>(33u + (reportCount - 1u) * 9u);
  if (latest + 9u > length) return false;
  output[0] = decodeSonyTouchPoint(&body[latest + 1u], 1919, 941);
  output[1] = decodeSonyTouchPoint(&body[latest + 5u], 1919, 941);
  return true;
}

inline bool decodeDualSenseUsbTouch(
    const uint8_t* body,
    uint16_t length,
    ControllerTouchContact output[2]) {
  if (output == nullptr) return false;
  output[0] = {};
  output[1] = {};
  if (body == nullptr || length < 40u) return false;
  output[0] = decodeSonyTouchPoint(&body[32], 1919, 1079);
  output[1] = decodeSonyTouchPoint(&body[36], 1919, 1079);
  return true;
}
// The HORI Wireless Fighting Commander OCTA Pro uses DualSense-style
// two-contact packing, but its PS4 and PS5 USB personalities place the pair at
// different offsets. Live 0F0D:01CA reports use body offsets 34/38, while
// 0F0D:01C8 uses 31/35.
inline bool decodeHoriOctaUsbTouch(
    const uint8_t* body,
    uint16_t length,
    uint16_t productId,
    ControllerTouchContact output[2]) {
  if (output == nullptr) return false;
  output[0] = {};
  output[1] = {};
  const uint16_t first = productId == 0x01CAu ? 34u : 31u;
  if (body == nullptr || length < first + 8u) return false;
  output[0] = decodeSonyTouchPoint(&body[first], 1919, 1079);
  output[1] = decodeSonyTouchPoint(&body[first + 4u], 1919, 1079);
  return true;
}
