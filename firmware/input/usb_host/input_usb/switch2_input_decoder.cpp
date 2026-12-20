/*
 * SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 amccomb
 */

#include "switch2_input_decoder.h"

#include <limits.h>

namespace {

constexpr uint8_t kReportId = 0x09;
constexpr uint16_t kReportLength = 64;

struct AxisCalibration {
  uint16_t minimum;
  uint16_t center;
  uint16_t maximum;
};

// Initial wired calibration from verified Switch 2 Pro captures. The neutral
// deadzone in the normal output pipeline absorbs normal unit-to-unit variance.
constexpr AxisCalibration kLeftX = {437, 2043, 3582};
constexpr AxisCalibration kLeftY = {661, 2168, 3670};
constexpr AxisCalibration kRightX = {628, 2223, 3656};
constexpr AxisCalibration kRightY = {471, 2030, 3626};

uint16_t unpackAxisX(const uint8_t* data) {
  return static_cast<uint16_t>(data[0]) |
         ((static_cast<uint16_t>(data[1]) & 0x0F) << 8);
}

uint16_t unpackAxisY(const uint8_t* data) {
  return (static_cast<uint16_t>(data[1]) >> 4) |
         (static_cast<uint16_t>(data[2]) << 4);
}

int32_t scaleAxis(uint16_t raw, const AxisCalibration& calibration,
                  bool invert = false) {
  if (raw == calibration.center) {
    return 0;
  }
  if (!invert) {
    if (raw < calibration.center) {
      const int32_t span =
          static_cast<int32_t>(calibration.center - calibration.minimum);
      if (span <= 0 || raw <= calibration.minimum) {
        return INT16_MIN;
      }
      return -static_cast<int32_t>(
          (static_cast<uint32_t>(calibration.center - raw) * 32768u) /
          static_cast<uint32_t>(span));
    }

    const int32_t span =
        static_cast<int32_t>(calibration.maximum - calibration.center);
    if (span <= 0 || raw >= calibration.maximum) {
      return INT16_MAX;
    }
    return static_cast<int32_t>(
        (static_cast<uint32_t>(raw - calibration.center) * 32767u) /
        static_cast<uint32_t>(span));
  }

  // Nintendo packed stick Y increases upward; neutral frames use negative up.
  if (raw > calibration.center) {
    const int32_t span =
        static_cast<int32_t>(calibration.maximum - calibration.center);
    if (span <= 0 || raw >= calibration.maximum) {
      return INT16_MIN;
    }
    return -static_cast<int32_t>(
        (static_cast<uint32_t>(raw - calibration.center) * 32768u) /
        static_cast<uint32_t>(span));
  }

  const int32_t span =
      static_cast<int32_t>(calibration.center - calibration.minimum);
  if (span <= 0 || raw <= calibration.minimum) {
    return INT16_MAX;
  }
  return static_cast<int32_t>(
      (static_cast<uint32_t>(calibration.center - raw) * 32767u) /
      static_cast<uint32_t>(span));
}

}  // namespace

bool inputusb_is_switch2_input_report(const uint8_t* report, uint16_t len) {
  return report != nullptr && len >= kReportLength &&
         report[0] == kReportId;
}

bool inputusb_decode_switch2_input_report(const uint8_t* report, uint16_t len,
                                          usb_input_report_t* out) {
  if (out == nullptr || !inputusb_is_switch2_input_report(report, len)) {
    return false;
  }

  usb_input_report_t decoded = {};
  const uint8_t rightButtons = report[3];
  const uint8_t leftButtons = report[4];
  const uint8_t systemButtons = report[5];

  // Normalize Nintendo's printed labels by physical diamond position.
  decoded.A = (rightButtons >> 0) & 1;  // Nintendo B, south.
  decoded.B = (rightButtons >> 1) & 1;  // Nintendo A, east.
  decoded.X = (rightButtons >> 2) & 1;  // Nintendo Y, west.
  decoded.Y = (rightButtons >> 3) & 1;  // Nintendo X, north.
  decoded.R1 = (rightButtons >> 4) & 1;
  decoded.R2 = (rightButtons >> 5) & 1;
  decoded.START = (rightButtons >> 6) & 1;
  decoded.R3 = (rightButtons >> 7) & 1;

  decoded.PAD_D = (leftButtons >> 0) & 1;
  decoded.PAD_R = (leftButtons >> 1) & 1;
  decoded.PAD_L = (leftButtons >> 2) & 1;
  decoded.PAD_U = (leftButtons >> 3) & 1;
  decoded.L1 = (leftButtons >> 4) & 1;
  decoded.L2 = (leftButtons >> 5) & 1;
  decoded.SELECT = (leftButtons >> 6) & 1;
  decoded.L3 = (leftButtons >> 7) & 1;

  decoded.HOME = (systemButtons >> 0) & 1;
  decoded.CAPTURE = (systemButtons >> 1) & 1;
  // Preserve C, GL, and GR for the expanded neutral-frame EXTRA buttons.
  decoded.reserved_btns =
      (((systemButtons >> 4) & 1) << 0) |
      (((systemButtons >> 3) & 1) << 1) |
      (((systemButtons >> 2) & 1) << 2);

  decoded.LX.value = scaleAxis(unpackAxisX(report + 6), kLeftX);
  decoded.LX.precision = 16;
  decoded.LY.value = scaleAxis(unpackAxisY(report + 6), kLeftY, true);
  decoded.LY.precision = 16;
  decoded.RX.value = scaleAxis(unpackAxisX(report + 9), kRightX);
  decoded.RX.precision = 16;
  decoded.RY.value = scaleAxis(unpackAxisY(report + 9), kRightY, true);
  decoded.RY.precision = 16;

  decoded.CONFIG.DEVICE_TYPE = DEVICE_TYPE_SWITCH;
  decoded.CONFIG.HAS_BTN_HOME = 1;
  *out = decoded;
  return true;
}
